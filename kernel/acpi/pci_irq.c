/* PCI INTx routing from the ACPI _PRT (ACPI 6.5 6.2.13), link devices (6.2.13 + PNP0C0F,
 * _CRS/_PRS/_SRS), and irq_register_pci (<kernel/acpi_irq.h>).
 *
 * A PCI function signals INTA#..INTD# (config 0x3D: 1..4). The firmware's _PRT, one per
 * root bridge (and optionally per PCI-to-PCI bridge), maps (device number, pin) to either
 *   - a GSI directly (Source = 0, SourceIndex = GSI; level-triggered, active-low), or
 *   - a "link device" (Source = \_SB.LNKA ...): an interrupt router input whose current
 *     setting (_CRS) gives the GSI, trigger mode and polarity; a link that is not yet
 *     configured gets one of its _PRS choices through _SRS.
 * A device behind a bridge without a _PRT uses the bridge's own slot and the standard
 * swizzle (PCI-to-PCI Bridge Architecture spec 1.2, 9.1): pin' = (pin + device) mod 4,
 * repeated up to the root bus.
 * \_PIC(1) was evaluated before anything here (bringup.c), so the firmware gives us its
 * IOAPIC ("APIC mode") table, not the 8259 one. */
#include "acpi.h"
#include "accommon.h"
#include "acpi_internal.h"
#include <kernel/acpi_irq.h>
#include <kernel/kerrno.h>
#include <kernel/mm.h>
#include <kernel/pci.h>
#include <kernel/printk.h>
#include <kernel/string.h>
#include <kernel/timer.h>

#define MAX_ROOTS  8
#define MAX_PRTS   32
#define MAX_LINKS  32
#define MAX_ROUTES 64

struct prt_entry { uint8_t dev, pin; ACPI_HANDLE link; uint32_t index; };
struct prt { ACPI_HANDLE owner; struct prt_entry *e; int n; };
struct root { ACPI_HANDLE h; uint16_t seg; uint8_t bus; struct prt *prt; };
struct link { ACPI_HANDLE h; uint32_t gsi; uint8_t level, low, ok; int users; };
/* What irq_register_pci did, for the log and k36_kinfo. */
struct route {
    uint16_t seg; uint8_t bus, dev, func, pin;
    uint32_t gsi; uint8_t level, low;
    char via[48];
    int vector;
};

static struct root roots[MAX_ROOTS];
static int nroots;
static struct prt prts[MAX_PRTS];
static int nprts;
static struct link links[MAX_LINKS];
static int nlinks;
static struct route routes[MAX_ROUTES];
static int nroutes;
static int ready;

/* Parse a _PRT into our own table (the ACPICA buffer is freed). */
static struct prt *prt_load(ACPI_HANDLE owner) {
    for (int i = 0; i < nprts; i++) if (prts[i].owner == owner) return prts[i].e ? &prts[i] : NULL;
    if (nprts >= MAX_PRTS) return NULL;
    struct prt *p = &prts[nprts++];
    p->owner = owner;
    ACPI_BUFFER buf = { ACPI_ALLOCATE_BUFFER, NULL };
    uint64_t t0 = timer_ns();
    ACPI_STATUS st = AcpiGetIrqRoutingTable(owner, &buf);
    if (ACPI_FAILURE(st)) {
        if (st != AE_NOT_FOUND) {
            char path[64];
            kprintf("acpi: %s._PRT: %s\n", acpi_path(owner, path, sizeof path), AcpiFormatException(st));
        }
        return NULL;
    }
    int n = 0;
    for (uint8_t *q = buf.Pointer; ((ACPI_PCI_ROUTING_TABLE *)q)->Length; q += ((ACPI_PCI_ROUTING_TABLE *)q)->Length) n++;
    p->e = kzalloc(sizeof(struct prt_entry) * (size_t)(n ? n : 1));
    if (!p->e) { AcpiOsFree(buf.Pointer); return NULL; }
    for (uint8_t *q = buf.Pointer; ((ACPI_PCI_ROUTING_TABLE *)q)->Length; q += ((ACPI_PCI_ROUTING_TABLE *)q)->Length) {
        ACPI_PCI_ROUTING_TABLE *r = (ACPI_PCI_ROUTING_TABLE *)q;
        struct prt_entry *e = &p->e[p->n];
        e->dev = (uint8_t)((r->Address >> 16) & 0x1F);     /* low word is 0xFFFF: any function */
        e->pin = (uint8_t)r->Pin;
        e->index = r->SourceIndex;
        e->link = NULL;
        if (r->Source[0]) {
            if (ACPI_FAILURE(AcpiGetHandle(owner, r->Source, &e->link))) {
                kprintf("acpi: _PRT link '%s' not found\n", r->Source);
                continue;
            }
        }
        p->n++;
    }
    AcpiOsFree(buf.Pointer);
    char path[64];
    acpi_dbg("acpi: %s._PRT: %d entries (%lu us)\n", acpi_path(owner, path, sizeof path), p->n,
             (unsigned long)((timer_ns() - t0) / 1000));
    return p;
}

/* ---- link devices ---------------------------------------------------------------------- */

struct irq_pick { int found; uint32_t gsi; uint8_t level, low; ACPI_RESOURCE *res; };

static ACPI_STATUS crs_cb(ACPI_RESOURCE *r, void *ctx) {
    struct irq_pick *p = ctx;
    if (p->found) return AE_OK;
    if (r->Type == ACPI_RESOURCE_TYPE_IRQ && r->Data.Irq.InterruptCount) {
        p->gsi = r->Data.Irq.Interrupts[0];
        p->level = r->Data.Irq.Triggering == ACPI_LEVEL_SENSITIVE;
        p->low = r->Data.Irq.Polarity == ACPI_ACTIVE_LOW;
        p->found = 1;
        p->res = r;
    } else if (r->Type == ACPI_RESOURCE_TYPE_EXTENDED_IRQ && r->Data.ExtendedIrq.InterruptCount) {
        p->gsi = r->Data.ExtendedIrq.Interrupts[0];
        p->level = r->Data.ExtendedIrq.Triggering == ACPI_LEVEL_SENSITIVE;
        p->low = r->Data.ExtendedIrq.Polarity == ACPI_ACTIVE_LOW;
        p->found = 1;
        p->res = r;
    }
    return AE_OK;
}

/* Choose one of the link's possible interrupts (_PRS) - the one fewest other links use,
 * since sharing a level-triggered line costs every device on it a handler call - and set it
 * with _SRS (ACPI 6.5 6.2.16), using the _PRS descriptor itself as the template. */
static int link_configure(struct link *l) {
    ACPI_BUFFER prs = { ACPI_ALLOCATE_BUFFER, NULL };
    char path[64];
    acpi_path(l->h, path, sizeof path);
    if (ACPI_FAILURE(AcpiGetPossibleResources(l->h, &prs))) {
        kprintf("acpi: link %s is disabled and has no _PRS\n", path);
        return -1;
    }
    ACPI_RESOURCE *tmpl = NULL;
    uint32_t best = 0;
    int best_users = 1 << 30;
    for (ACPI_RESOURCE *r = prs.Pointer; r->Type != ACPI_RESOURCE_TYPE_END_TAG && r->Length;
         r = ACPI_NEXT_RESOURCE(r)) {
        int n = 0;
        uint32_t v[32];
        if (r->Type == ACPI_RESOURCE_TYPE_IRQ)
            for (int i = 0; i < r->Data.Irq.InterruptCount && n < 32; i++) v[n++] = r->Data.Irq.Interrupts[i];
        else if (r->Type == ACPI_RESOURCE_TYPE_EXTENDED_IRQ)
            for (int i = 0; i < r->Data.ExtendedIrq.InterruptCount && n < 32; i++) v[n++] = r->Data.ExtendedIrq.Interrupts[i];
        else continue;
        for (int i = 0; i < n; i++) {
            int users = 0;
            for (int k = 0; k < nlinks; k++) if (links[k].ok && links[k].gsi == v[i]) users += 1 + links[k].users;
            if (v[i] && users < best_users) { best_users = users; best = v[i]; tmpl = r; }
        }
        if (tmpl) break;
    }
    if (!tmpl) { AcpiOsFree(prs.Pointer); kprintf("acpi: link %s: no usable _PRS interrupt\n", path); return -1; }
    /* New list: the template with exactly one interrupt, then an end tag. */
    uint32_t len = tmpl->Length + ACPI_RS_SIZE_MIN;
    uint8_t *mem = kzalloc(len + 16);
    if (!mem) { AcpiOsFree(prs.Pointer); return -1; }
    ACPI_RESOURCE *r = (ACPI_RESOURCE *)mem;
    memcpy(r, tmpl, tmpl->Length);
    if (r->Type == ACPI_RESOURCE_TYPE_IRQ) { r->Data.Irq.InterruptCount = 1; r->Data.Irq.Interrupts[0] = (uint8_t)best; }
    else { r->Data.ExtendedIrq.InterruptCount = 1; r->Data.ExtendedIrq.Interrupts[0] = best; }
    ACPI_RESOURCE *end = ACPI_NEXT_RESOURCE(r);
    end->Type = ACPI_RESOURCE_TYPE_END_TAG;
    end->Length = ACPI_RS_SIZE_MIN;
    ACPI_BUFFER in = { len, mem };
    ACPI_STATUS st = AcpiSetCurrentResources(l->h, &in);
    kfree(mem);
    AcpiOsFree(prs.Pointer);
    if (ACPI_FAILURE(st)) { kprintf("acpi: link %s._SRS(%u): %s\n", path, best, AcpiFormatException(st)); return -1; }
    kprintf("acpi: link %s set to interrupt %u (_SRS)\n", path, best);
    return 0;
}

static struct link *link_get(ACPI_HANDLE h) {
    for (int i = 0; i < nlinks; i++) if (links[i].h == h) return links[i].ok ? &links[i] : NULL;
    if (nlinks >= MAX_LINKS) return NULL;
    struct link *l = &links[nlinks++];
    l->h = h;
    for (int attempt = 0; attempt < 2; attempt++) {
        ACPI_BUFFER crs = { ACPI_ALLOCATE_BUFFER, NULL };
        struct irq_pick pick = { 0 };
        if (ACPI_SUCCESS(AcpiGetCurrentResources(h, &crs))) {
            AcpiWalkResourceBuffer(&crs, crs_cb, &pick);
            AcpiOsFree(crs.Pointer);
        }
        if (pick.found && pick.gsi) {
            l->gsi = pick.gsi;
            l->level = pick.level;
            l->low = pick.low;
            l->ok = 1;
            return l;
        }
        if (attempt == 0 && link_configure(l) < 0) break;
    }
    char path[64];
    kprintf("acpi: link %s has no current interrupt\n", acpi_path(h, path, sizeof path));
    return NULL;
}

/* ---- the PCI topology <-> namespace --------------------------------------------------- */

static struct root *root_for(uint16_t seg, uint8_t bus) {
    for (int i = 0; i < nroots; i++) if (roots[i].seg == seg && roots[i].bus == bus) return &roots[i];
    return NULL;
}

/* The PCI-to-PCI (or CardBus) bridge whose secondary bus is `bus`. */
static const struct pci_device *bridge_for(uint16_t seg, uint8_t bus) {
    for (int i = 0; i < pci_device_count(); i++) {
        const struct pci_device *b = pci_get_device(i);
        if (b->segment != seg || ((b->header_type & 0x7F) != 1 && (b->header_type & 0x7F) != 2)) continue;
        if (pci_read8(b, 0x19) == bus) return b;
    }
    return NULL;
}

static ACPI_HANDLE child_with_adr(ACPI_HANDLE parent, uint32_t adr) {
    ACPI_HANDLE child = NULL;
    while (ACPI_SUCCESS(AcpiGetNextObject(ACPI_TYPE_DEVICE, parent, child, &child))) {
        uint64_t a;
        if (acpi_eval_int(child, "_ADR", &a) == 0 && a == adr) return child;
    }
    return NULL;
}

/* The namespace node of a PCI function, if the firmware describes it. Remembered per
 * function: finding it evaluates _ADR of every sibling, and QEMU's i440fx DSDT alone has
 * 32 hot-plug slot objects under \_SB.PCI0. */
#define MAX_HCACHE 32
static struct { const struct pci_device *d; ACPI_HANDLE h; } hcache[MAX_HCACHE];
static int nhcache;

static ACPI_HANDLE handle_for(const struct pci_device *d, int depth);
static ACPI_HANDLE handle_lookup(const struct pci_device *d, int depth);
static ACPI_HANDLE handle_for(const struct pci_device *d, int depth) {
    for (int i = 0; i < nhcache; i++) if (hcache[i].d == d) return hcache[i].h;
    ACPI_HANDLE h = handle_lookup(d, depth);
    if (nhcache < MAX_HCACHE) { hcache[nhcache].d = d; hcache[nhcache].h = h; nhcache++; }
    return h;
}

static ACPI_HANDLE handle_lookup(const struct pci_device *d, int depth) {
    if (depth > 8) return NULL;
    ACPI_HANDLE parent;
    struct root *r = root_for(d->segment, d->bus);
    if (r) parent = r->h;
    else {
        const struct pci_device *b = bridge_for(d->segment, d->bus);
        parent = b ? handle_for(b, depth + 1) : NULL;
    }
    return parent ? child_with_adr(parent, ((uint32_t)d->dev << 16) | d->func) : NULL;
}

static int prt_lookup(struct prt *p, uint8_t dev, uint8_t pin, uint32_t *gsi, int *level, int *low,
                      char *via, size_t cap) {
    for (int i = 0; i < p->n; i++) {
        struct prt_entry *e = &p->e[i];
        if (e->dev != dev || e->pin != pin) continue;
        char path[64];
        if (!e->link) {
            /* Hard-wired GSI: PCI interrupts are level-triggered, active-low (PCI 3.0
             * 2.2.6); ACPI gives no flags for this form. */
            *gsi = e->index;
            *level = 1;
            *low = 1;
            ksnprintf(via, cap, "%s._PRT", acpi_path(p->owner, path, sizeof path));
            return 0;
        }
        struct link *l = link_get(e->link);
        if (!l) return -EIO;
        *gsi = l->gsi;
        *level = l->level;
        *low = l->low;
        ksnprintf(via, cap, "%s", acpi_path(e->link, path, sizeof path));
        return 0;
    }
    return -ENOENT;
}

static int route(const struct pci_device *dev, uint32_t *gsi, int *level, int *low, char *via, size_t cap) {
    if (!ready) return -ENODEV;
    uint8_t pin = pci_read8(dev, 0x3D);
    if (pin < 1 || pin > 4) return -ENODEV;
    struct pci_device cur = *dev;
    uint8_t p = (uint8_t)(pin - 1);
    for (int depth = 0; depth < 8; depth++) {
        struct root *r = root_for(cur.segment, cur.bus);
        if (r) return r->prt ? prt_lookup(r->prt, cur.dev, p, gsi, level, low, via, cap) : -ENOENT;
        const struct pci_device *b = bridge_for(cur.segment, cur.bus);
        if (!b) return -ENOENT;
        ACPI_HANDLE bh = handle_for(b, 0);
        struct prt *bp = bh ? prt_load(bh) : NULL;
        if (bp) return prt_lookup(bp, cur.dev, p, gsi, level, low, via, cap);
        p = (uint8_t)((p + cur.dev) % 4);            /* the swizzle through the bridge */
        cur = *b;
    }
    return -ENOENT;
}

int acpi_pci_route(const struct pci_device *dev, uint32_t *gsi, int *level, int *active_low) {
    char via[48];
    return route(dev, gsi, level, active_low, via, sizeof via);
}

static void slot_name(const struct pci_device *d, char *buf, size_t cap) {
    if (d->segment) ksnprintf(buf, cap, "%04x:%02x:%02x.%x", d->segment, d->bus, d->dev, d->func);
    else ksnprintf(buf, cap, "%02x:%02x.%x", d->bus, d->dev, d->func);
}

int irq_register_pci(const struct pci_device *dev, irq_handler_t handler, void *ctx) {
    if (!dev || !handler) return -EINVAL;
    uint32_t gsi;
    int level, low;
    char via[48], name[24];
    slot_name(dev, name, sizeof name);
    int r = route(dev, &gsi, &level, &low, via, sizeof via);
    uint8_t pin = pci_read8(dev, 0x3D);
    if (r < 0) {
        if (r == -ENOENT) kprintf("acpi: route %s INT%c: no _PRT entry\n", name, 'A' + (pin ? pin - 1 : 0));
        return r;
    }
    int vec = acpi_gsi_add(gsi, level, low, NULL, handler, ctx, name);
    kprintf("acpi: route %s INT%c -> GSI %u (%s, active-%s) via %s%s\n", name, 'A' + pin - 1, gsi,
            level ? "level" : "edge", low ? "low" : "high", via, vec < 0 ? ": IOAPIC setup FAILED" : "");
    if (vec < 0) return -EIO;
    if (nroutes < MAX_ROUTES) {
        struct route *ro = &routes[nroutes++];
        *ro = (struct route){ dev->segment, dev->bus, dev->dev, dev->func, pin, gsi, (uint8_t)level, (uint8_t)low, "", vec };
        strlcpy(ro->via, via, sizeof ro->via);
    }
    return vec;
}

int irq_unregister_pci(const struct pci_device *dev, irq_handler_t handler, void *ctx) {
    if (!dev) return -ENOENT;
    for (int i = 0; i < nroutes; i++) {
        struct route *ro = &routes[i];
        if (ro->seg != dev->segment || ro->bus != dev->bus || ro->dev != dev->dev || ro->func != dev->func)
            continue;
        if (acpi_gsi_remove(ro->gsi, NULL, handler, ctx) < 0) continue;
        routes[i] = routes[--nroutes];          /* forget it (lsacpi -r: REGISTERED 0) */
        return 0;
    }
    return -ENOENT;
}

/* ---- discovery -------------------------------------------------------------------------- */

static ACPI_STATUS root_cb(ACPI_HANDLE h, UINT32 level, void *ctx, void **ret) {
    (void)level; (void)ctx; (void)ret;
    for (int i = 0; i < nroots; i++) if (roots[i].h == h) return AE_OK;
    if (nroots >= MAX_ROOTS) return AE_OK;
    struct root *r = &roots[nroots++];
    uint64_t v;
    r->h = h;
    r->seg = acpi_eval_int(h, "_SEG", &v) == 0 ? (uint16_t)v : 0;
    r->bus = acpi_eval_int(h, "_BBN", &v) == 0 ? (uint8_t)v : 0;
    r->prt = prt_load(h);
    char path[64];
    kprintf("acpi: PCI root bridge %s: segment %u bus %u, _PRT %s (%d entries)\n",
            acpi_path(h, path, sizeof path), r->seg, r->bus, r->prt ? "yes" : "none",
            r->prt ? r->prt->n : 0);
    return AE_OK;
}

void acpi_pci_irq_init(void) {
    /* PNP0A08 (PCI Express) root bridges normally list PNP0A03 as _CID; ask for both. */
    AcpiGetDevices("PNP0A03", root_cb, NULL, NULL);
    AcpiGetDevices("PNP0A08", root_cb, NULL, NULL);
    ready = nroots > 0;
    if (!ready) { kprintf("acpi: no PCI root bridge in the namespace: no INTx routing\n"); return; }
    /* Log what every PCI function with an INTx pin would get (without programming
     * anything): the boot log then documents the routing even for devices whose driver
     * polls. Links are resolved (and set with _SRS if needed) here, once. */
    for (int i = 0; i < pci_device_count(); i++) {
        const struct pci_device *d = pci_get_device(i);
        uint32_t gsi;
        int level, low;
        char via[48], name[24];
        uint8_t pin = pci_read8(d, 0x3D);
        if (pin < 1 || pin > 4) continue;
        slot_name(d, name, sizeof name);
        int r = route(d, &gsi, &level, &low, via, sizeof via);
        if (r == 0) acpi_dbg("acpi: prt %s INT%c -> GSI %u (%s, active-%s) via %s\n", name, 'A' + pin - 1,
                             gsi, level ? "level" : "edge", low ? "low" : "high", via);
        else kprintf("acpi: prt %s INT%c: no route (%d)\n", name, 'A' + pin - 1, r);
    }
}

void acpi_pci_irq_report(struct acpi_text *t) {
    acpi_tprintf(t, "# SLOT PIN GSI TRIGGER POLARITY REGISTERED SOURCE\n");
    for (int i = 0; ready && i < pci_device_count(); i++) {
        const struct pci_device *d = pci_get_device(i);
        uint8_t pin = pci_read8(d, 0x3D);
        if (pin < 1 || pin > 4) continue;
        uint32_t gsi;
        int level, low;
        char via[48], name[24];
        slot_name(d, name, sizeof name);
        int reg = 0;
        for (int k = 0; k < nroutes; k++)
            if (routes[k].seg == d->segment && routes[k].bus == d->bus && routes[k].dev == d->dev &&
                routes[k].func == d->func) reg = 1;
        if (route(d, &gsi, &level, &low, via, sizeof via) == 0)
            acpi_tprintf(t, "%s INT%c %u %s %s %d %s\n", name, 'A' + pin - 1, gsi, level ? "level" : "edge",
                         low ? "low" : "high", reg, via);
        else
            acpi_tprintf(t, "%s INT%c - - - 0 -\n", name, 'A' + pin - 1);
    }
}
