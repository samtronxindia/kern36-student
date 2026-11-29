/* Global System Interrupts (GSIs) for ACPI and PCI INTx: IOAPIC redirection entries with
 * the trigger mode and polarity that ACPI tells us, several handlers per line (PCI INTx
 * lines are level-triggered and shared, PCI 3.0 2.2.6), and storm protection.
 *
 * Why not irq_register_isa (apic.c)? That API knows ISA IRQs 0-15 with ISA defaults; PCI
 * interrupts arrive on GSIs 16+ (or on ISA-range GSIs with level/active-low polarity) and
 * may be shared. The kernel core's IOAPIC code is static inside apic.c, so this file
 * reads the MADT itself and keeps its own mapping of each IOAPIC. Both files touch the
 * IOAPIC's IOREGSEL/IOWIN pair; ours is always under irq_save(), apic.c only writes from
 * process context at driver init. Lines are allocated here only for GSIs that apic.c does
 * not own (a GSI with an ISA IRQ already registered through irq_register_isa is refused).
 *
 * One vector per GSI (irq_alloc_vector); its handler gsi_dispatch calls every handler on
 * the line; the core sends the single LAPIC EOI after it returns, which (with the IOAPIC's
 * directed EOI by broadcast) clears Remote-IRR of a level-triggered entry. A handler of a
 * shared level line must clear its device's interrupt condition before returning, or the
 * line fires again at once.
 *
 * Storm protection: a level line that stays asserted (a device nobody acknowledges, or a
 * wrong polarity) would re-interrupt forever and the machine would make no progress. If a
 * line takes more than STORM_LIMIT interrupts within STORM_WINDOW_NS - or STORM_UNCLAIMED
 * interrupts in a row that no handler claimed (only handlers that can say so count) - it
 * is masked at the IOAPIC and logged. Drivers keep working by polling. */
#include "acpi_internal.h"
#include <kernel/acpi.h>
#include <kernel/core.h>
#include <kernel/io.h>
#include <kernel/irq.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/string.h>
#include <kernel/timer.h>

#define MAX_IOAPICS 8
#define MAX_LINES   48
#define MAX_HANDLERS 8                    /* per line */
#define STORM_WINDOW_NS  100000000ULL     /* 100 ms */
#define STORM_LIMIT      5000             /* > 50,000 interrupts/s on one line */
#define STORM_UNCLAIMED  100000           /* Linux "nobody cared" uses 99,900 of 100,000 */

struct ioapic { volatile uint32_t *regs; uint32_t gsi_base, nredir; };
static struct ioapic ioapics[MAX_IOAPICS];
static int nioapics, madt_parsed;

struct iso { uint8_t used, level, low; uint32_t gsi; };  /* ISA IRQ -> GSI overrides */
static struct iso isos[16];

struct handler {
    acpi_gsi_fn fn;                       /* returns 1 if claimed */
    irq_handler_t h;                      /* or a plain kernel handler (claim unknown) */
    void *ctx;
    char who[24];
};
struct line {
    uint32_t gsi;
    uint8_t level, low, masked, used;
    int vector;
    int nh;
    struct handler hs[MAX_HANDLERS];
    uint64_t count, window_start, window_count, unclaimed_run;
};
static struct line lines[MAX_LINES];

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint16_t rd16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }

static void parse_madt(void) {
    if (madt_parsed) return;
    madt_parsed = 1;
    const struct acpi_sdt_header *madt = acpi_find_table("APIC", 0);
    if (!madt || madt->length < 44) return;
    const uint8_t *m = (const uint8_t *)madt;
    for (uint32_t off = 44; off + 2 <= madt->length;) {
        const uint8_t *e = m + off;
        uint8_t type = e[0], len = e[1];
        if (len < 2 || off + len > madt->length) break;
        if (type == 1 && len >= 12 && nioapics < MAX_IOAPICS) {
            struct ioapic *io = &ioapics[nioapics];
            io->regs = vmm_map_mmio(rd32(e + 4), 0x20);
            io->gsi_base = rd32(e + 8);
            if (io->regs) {
                io->regs[0] = 1;                              /* IOAPICVER */
                io->nredir = ((io->regs[4] >> 16) & 0xFF) + 1;
                nioapics++;
            }
        } else if (type == 2 && len >= 10 && e[2] == 0 && e[3] < 16) {
            /* MPS INTI flags (ACPI 6.5 Table 5.26): polarity 1:0, trigger 3:2;
             * 00 = conforms to the bus (decided by the caller's defaults). */
            struct iso *s = &isos[e[3]];
            uint16_t fl = rd16(e + 8);
            s->used = 1;
            s->gsi = rd32(e + 4);
            s->low = (fl & 3) == 3 ? 1 : (fl & 3) == 1 ? 0 : 0xFF;
            s->level = ((fl >> 2) & 3) == 3 ? 1 : ((fl >> 2) & 3) == 1 ? 0 : 0xFF;
        }
        off += len;
    }
}

uint32_t acpi_isa_to_gsi(uint8_t irq, int dflt_level, int dflt_low, int *level, int *low) {
    parse_madt();
    *level = dflt_level;
    *low = dflt_low;
    if (irq < 16 && isos[irq].used) {
        if (isos[irq].level != 0xFF) *level = isos[irq].level;
        if (isos[irq].low != 0xFF) *low = isos[irq].low;
        return isos[irq].gsi;
    }
    return irq;
}

static struct ioapic *ioapic_for(uint32_t gsi) {
    for (int i = 0; i < nioapics; i++)
        if (gsi >= ioapics[i].gsi_base && gsi < ioapics[i].gsi_base + ioapics[i].nredir) return &ioapics[i];
    return NULL;
}

/* Redirection entry for gsi: masked first so a half-written entry never delivers. */
static void redir_write(uint32_t gsi, uint32_t low, uint32_t dest) {
    struct ioapic *io = ioapic_for(gsi);
    if (!io) return;
    uint32_t reg = 0x10 + 2 * (gsi - io->gsi_base);
    uint64_t f = irq_save();
    io->regs[0] = reg; io->regs[4] = 1u << 16;
    io->regs[0] = reg + 1; io->regs[4] = dest << 24;
    io->regs[0] = reg; io->regs[4] = low;
    irq_restore(f);
}

static void redir_mask(uint32_t gsi, int masked) {
    struct ioapic *io = ioapic_for(gsi);
    if (!io) return;
    uint32_t reg = 0x10 + 2 * (gsi - io->gsi_base);
    uint64_t f = irq_save();
    io->regs[0] = reg;
    uint32_t v = io->regs[4];
    v = masked ? (v | (1u << 16)) : (v & ~(1u << 16));
    io->regs[0] = reg;
    io->regs[4] = v;
    irq_restore(f);
}

/* Is the entry already programmed by someone else (apic.c: an ISA IRQ, an NMI source)? */
static int redir_in_use(uint32_t gsi) {
    struct ioapic *io = ioapic_for(gsi);
    if (!io) return 0;
    uint64_t f = irq_save();
    io->regs[0] = 0x10 + 2 * (gsi - io->gsi_base);
    uint32_t v = io->regs[4];
    irq_restore(f);
    return !(v & (1u << 16)) || ((v >> 8) & 7) == 4;    /* unmasked, or NMI delivery */
}

static void storm(struct line *l, const char *why) {
    l->masked = 1;
    redir_mask(l->gsi, 1);
    kprintf("acpi: interrupt storm on GSI %u (%s): line MASKED; devices on it:", l->gsi, why);
    for (int i = 0; i < l->nh; i++) kprintf(" %s", l->hs[i].who);
    kprintf(" (drivers must fall back to polling)\n");
}

static void gsi_dispatch(struct interrupt_frame *f, void *ctx) {
    struct line *l = ctx;
    int claimed = 0, unknown = 0;
    l->count++;
    for (int i = 0; i < l->nh; i++) {
        struct handler *h = &l->hs[i];
        if (h->fn) claimed |= h->fn(h->ctx) ? 1 : 0;
        else if (h->h) { h->h(f, h->ctx); unknown = 1; }
    }
    if (claimed || unknown) l->unclaimed_run = 0;
    else if (++l->unclaimed_run >= STORM_UNCLAIMED) { storm(l, "nobody claimed it"); return; }
    uint64_t now = timer_ns();
    if (now - l->window_start > STORM_WINDOW_NS) { l->window_start = now; l->window_count = 0; }
    if (++l->window_count > STORM_LIMIT && l->level)
        storm(l, "more than 5000 interrupts in 100 ms");
}

static struct line *line_find(uint32_t gsi) {
    for (int i = 0; i < MAX_LINES; i++) if (lines[i].used && lines[i].gsi == gsi) return &lines[i];
    return NULL;
}

int acpi_gsi_add(uint32_t gsi, int level, int active_low, acpi_gsi_fn fn, irq_handler_t h,
                 void *ctx, const char *who) {
    parse_madt();
    if ((!fn && !h) || !lapic_ready()) return -1;
    if (!ioapic_for(gsi)) {
        kprintf("acpi: GSI %u is not on any IOAPIC (%s)\n", gsi, who);
        return -1;
    }
    uint64_t fl = irq_save();
    struct line *l = line_find(gsi);
    if (l) {
        if (l->level != level || l->low != active_low)
            kprintf("acpi: GSI %u: %s wants %s/%s but the line is %s/%s; keeping the first\n", gsi,
                    who, level ? "level" : "edge", active_low ? "low" : "high",
                    l->level ? "level" : "edge", l->low ? "low" : "high");
        if (!l->level && l->nh > 0) {
            /* Edge-triggered lines cannot be shared reliably (a second edge while the
             * line is still high is lost). */
            irq_restore(fl);
            kprintf("acpi: GSI %u is edge-triggered and already used; not sharing with %s\n", gsi, who);
            return -1;
        }
        if (l->nh >= MAX_HANDLERS) { irq_restore(fl); return -1; }
    } else {
        if (redir_in_use(gsi)) {
            irq_restore(fl);
            kprintf("acpi: GSI %u already programmed by the kernel core (ISA IRQ?); not used for %s\n", gsi, who);
            return -1;
        }
        for (int i = 0; i < MAX_LINES && !l; i++) if (!lines[i].used) l = &lines[i];
        if (!l) { irq_restore(fl); return -1; }
        memset(l, 0, sizeof *l);
        l->used = 1;
        l->gsi = gsi;
        l->level = (uint8_t)level;
        l->low = (uint8_t)active_low;
        l->vector = irq_alloc_vector(gsi_dispatch, l);
        if (l->vector < 0) { l->used = 0; irq_restore(fl); return -1; }
    }
    struct handler *hd = &l->hs[l->nh];
    hd->fn = fn;
    hd->h = h;
    hd->ctx = ctx;
    strlcpy(hd->who, who ? who : "?", sizeof hd->who);
    l->nh++;
    if (l->nh == 1 && !l->masked) {
        /* Fixed delivery, physical destination = the BSP (the only CPU we run). */
        uint32_t low = (uint32_t)l->vector | (l->level ? 1u << 15 : 0) | (l->low ? 1u << 13 : 0);
        redir_write(gsi, low, lapic_id());
    }
    int vec = l->vector;
    irq_restore(fl);
    return vec;
}

int acpi_gsi_remove(uint32_t gsi, acpi_gsi_fn fn, irq_handler_t h, void *ctx) {
    uint64_t fl = irq_save();
    struct line *l = line_find(gsi);
    int r = -1;
    for (int i = 0; l && i < l->nh; i++) {
        if (l->hs[i].fn == fn && l->hs[i].h == h && l->hs[i].ctx == ctx) {
            memmove(&l->hs[i], &l->hs[i + 1], (size_t)(l->nh - i - 1) * sizeof l->hs[0]);
            l->nh--;
            r = 0;
            /* The vector stays allocated to the line (there is no irq_free_vector);
             * with no handlers left the pin is masked, and a storm verdict is forgotten:
             * the next driver to register gets the line unmasked again. */
            if (l->nh == 0) {
                redir_mask(gsi, 1);
                l->masked = 0;
                l->unclaimed_run = l->window_count = 0;
            }
            break;
        }
    }
    irq_restore(fl);
    return r;
}

void acpi_gsi_report(struct acpi_text *t) {
    acpi_tprintf(t, "# GSI VECTOR TRIGGER POLARITY STATE COUNT DEVICES\n");
    for (int i = 0; i < MAX_LINES; i++) {
        struct line *l = &lines[i];
        if (!l->used) continue;
        char devs[200];
        int pos = 0;
        devs[0] = 0;
        for (int k = 0; k < l->nh && pos < (int)sizeof devs - 1; k++)
            pos += ksnprintf(devs + pos, sizeof devs - (size_t)pos, "%s%s", k ? " " : "", l->hs[k].who);
        acpi_tprintf(t, "%u 0x%x %s %s %s %lu %s\n", l->gsi, l->vector, l->level ? "level" : "edge",
                     l->low ? "low" : "high", l->masked ? "masked" : l->nh ? "on" : "off",
                     l->count, pos ? devs : "-");
    }
}
