/* Local APIC + IOAPIC setup from the ACPI MADT (ACPI 6.5 5.2.12; Intel SDM Vol. 3A ch. 10/11
 * "APIC"; 82093AA IOAPIC datasheet). Legacy 8259s are remapped to 0x20-0x2F and masked.
 *
 * The LAPIC is used in x2APIC mode when the firmware already enabled it (mandatory: leaving
 * x2APIC requires disabling the APIC entirely, SDM 10.12.5) or when the CPU supports it and
 * the DMAR table does not opt out; otherwise xAPIC via an uncached MMIO mapping. Both access
 * methods go through lapic_read/lapic_write, which take xAPIC register offsets. */
#include <kernel/acpi.h>
#include <kernel/core.h>
#include <kernel/io.h>
#include <kernel/irq.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/string.h>

#define ENABLE_X2APIC_IF_SUPPORTED 1

#define MSR_APIC_BASE 0x1B
#define APIC_BASE_BSP  (1ULL << 8)
#define APIC_BASE_EXTD (1ULL << 10)
#define APIC_BASE_EN   (1ULL << 11)

static volatile uint8_t *lapic_mmio;
static int x2apic;
static int lapic_on;

/* ---- Local APIC register access ---- */
uint32_t lapic_read(uint32_t reg) {
    if (x2apic) return (uint32_t)rdmsr(0x800 + (reg >> 4));
    return mmio_read32((const void *)(lapic_mmio + reg));
}
void lapic_write(uint32_t reg, uint32_t val) {
    if (x2apic) wrmsr(0x800 + (reg >> 4), val);
    else mmio_write32((void *)(lapic_mmio + reg), val);
}
uint32_t lapic_id(void) { return x2apic ? lapic_read(LAPIC_REG_ID) : lapic_read(LAPIC_REG_ID) >> 24; }
void lapic_eoi(void) { lapic_write(LAPIC_REG_EOI, 0); }
int lapic_ready(void) { return lapic_on; }
int lapic_is_x2apic(void) { return x2apic; }

/* ---- IOAPIC ---- */
#define MAX_IOAPICS 8
struct ioapic { volatile uint32_t *regs; uint32_t gsi_base, nredir; uint8_t id; };
static struct ioapic ioapics[MAX_IOAPICS];
static int nioapics;

static uint32_t ioapic_read(struct ioapic *io, uint32_t reg) {
    io->regs[0] = reg;      /* IOREGSEL at +0x00 */
    return io->regs[4];     /* IOWIN at +0x10 */
}
static void ioapic_write(struct ioapic *io, uint32_t reg, uint32_t val) {
    io->regs[0] = reg;
    io->regs[4] = val;
}
static struct ioapic *ioapic_for_gsi(uint32_t gsi) {
    for (int i = 0; i < nioapics; i++)
        if (gsi >= ioapics[i].gsi_base && gsi < ioapics[i].gsi_base + ioapics[i].nredir) return &ioapics[i];
    return NULL;
}

/* ISA IRQ -> GSI with polarity/trigger, defaults per ACPI 5.2.12.5 (identity, edge, high). */
struct isa_route { uint32_t gsi; uint8_t active_low, level; };
static struct isa_route isa[16];
static uint32_t bsp_apic_id;

#define REDIR_MASKED   (1u << 16)
#define REDIR_LEVEL    (1u << 15)
#define REDIR_ACTLOW   (1u << 13)
#define REDIR_DM_NMI   (4u << 8)

static void ioapic_set_redir(uint32_t gsi, uint32_t low, uint32_t dest) {
    struct ioapic *io = ioapic_for_gsi(gsi);
    if (!io) return;
    uint32_t pin = gsi - io->gsi_base;
    /* Mask while changing so a half-written entry never delivers. */
    ioapic_write(io, 0x10 + 2 * pin, REDIR_MASKED);
    ioapic_write(io, 0x11 + 2 * pin, dest << 24); /* physical destination APIC ID */
    ioapic_write(io, 0x10 + 2 * pin, low);
}

static void ioapic_set_mask(uint32_t gsi, int masked) {
    struct ioapic *io = ioapic_for_gsi(gsi);
    if (!io) return;
    uint32_t reg = 0x10 + 2 * (gsi - io->gsi_base);
    uint32_t v = ioapic_read(io, reg);
    ioapic_write(io, reg, masked ? (v | REDIR_MASKED) : (v & ~REDIR_MASKED));
}

static uint16_t rd16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

/* MPS INTI flags (ACPI Table 5.26): polarity bits 1:0, trigger bits 3:2;
 * 00 = "conforms to the bus" = active-high / edge for ISA. */
static void decode_inti(uint16_t flags, uint8_t *active_low, uint8_t *level) {
    if ((flags & 3) == 3) *active_low = 1; else if ((flags & 3) == 1) *active_low = 0;
    if (((flags >> 2) & 3) == 3) *level = 1; else if (((flags >> 2) & 3) == 1) *level = 0;
}

static void legacy_pic_disable(void) {
    /* ICW1-4: remap master to 0x20, slave to 0x28 so a stray/spurious 8259 interrupt
     * never aliases a CPU exception vector, then mask every line (OCW1). */
    outb(0x20, 0x11); io_wait(); outb(0xA0, 0x11); io_wait();
    outb(0x21, VEC_PIC_BASE); io_wait(); outb(0xA1, VEC_PIC_BASE + 8); io_wait();
    outb(0x21, 4); io_wait(); outb(0xA1, 2); io_wait();
    outb(0x21, 1); io_wait(); outb(0xA1, 1); io_wait();
    outb(0x21, 0xFF); outb(0xA1, 0xFF);
}

static void lapic_error_irq(struct interrupt_frame *f, void *ctx) {
    (void)f; (void)ctx;
    lapic_write(LAPIC_REG_ESR, 0); /* latch, then read (SDM 10.5.3) */
    kprintf("apic: LAPIC error, ESR=0x%x\n", lapic_read(LAPIC_REG_ESR));
}

/* LAPIC NMI entries from the MADT (applied after the LAPIC is enabled). */
struct lnmi { uint32_t uid; uint16_t flags; uint8_t lint; };
static struct lnmi lnmis[8];
static int nlnmi;

void apic_init(void) {
    uint32_t a, b, c, d;
    cpuid(1, 0, &a, &b, &c, &d);
    if (!(d & (1u << 9))) { kprintf("apic: CPU has no local APIC; interrupts unavailable\n"); return; }
    int cpu_x2 = (c >> 21) & 1;

    for (int i = 0; i < 16; i++) isa[i] = (struct isa_route){ (uint32_t)i, 0, 0 };

    const struct acpi_sdt_header *madt = acpi_find_table("APIC", 0);
    uint64_t madt_lapic = 0;
    int pcat_compat = 1, ncpus = 0, niso = 0;
    if (madt && madt->length >= 44) {
        const uint8_t *m = (const uint8_t *)madt;
        madt_lapic = rd32(m + 36);
        pcat_compat = rd32(m + 40) & 1;
        for (uint32_t off = 44; off + 2 <= madt->length;) {
            uint8_t type = m[off], len = m[off + 1];
            if (len < 2 || off + len > madt->length) break;
            const uint8_t *e = m + off;
            switch (type) {
            case 0: if (len >= 8 && (rd32(e + 4) & 3)) ncpus++; break;
            case 9: if (len >= 16 && (rd32(e + 8) & 3)) ncpus++; break;
            case 1:
                if (len >= 12 && nioapics < MAX_IOAPICS) {
                    struct ioapic *io = &ioapics[nioapics];
                    io->id = e[2];
                    io->gsi_base = rd32(e + 8);
                    io->regs = vmm_map_mmio(rd32(e + 4), 0x20);
                    if (!io->regs) break;
                    io->nredir = ((ioapic_read(io, 1) >> 16) & 0xFF) + 1;
                    nioapics++;
                }
                break;
            case 2:
                if (len >= 10 && e[2] == 0 && e[3] < 16) {
                    struct isa_route *r = &isa[e[3]];
                    r->gsi = rd32(e + 4);
                    decode_inti(rd16(e + 8), &r->active_low, &r->level);
                    niso++;
                }
                break;
            case 4:
                if (len >= 6 && nlnmi < 8) lnmis[nlnmi++] = (struct lnmi){ e[2] == 0xFF ? 0xFFFFFFFF : e[2], rd16(e + 3), e[5] };
                break;
            case 0xA:
                if (len >= 12 && nlnmi < 8) lnmis[nlnmi++] = (struct lnmi){ rd32(e + 4), rd16(e + 2), e[8] };
                break;
            case 5: if (len >= 12) madt_lapic = rd64(e + 4); break;
            default: break;
            }
            off += len;
        }
    } else {
        kprintf("apic: no MADT; using the LAPIC only, no IOAPIC (ISA IRQs unavailable)\n");
    }

    /* Only touch the 8259 ports if the platform says they exist (MADT PCAT_COMPAT). */
    if (pcat_compat) legacy_pic_disable();

    /* x2APIC opt-out (DMAR flags bit 1, Intel VT-d spec 8.1): honour it unless firmware
     * already switched to x2APIC. */
    int optout = 0;
    const struct acpi_sdt_header *dmar = acpi_find_table("DMAR", 0);
    if (dmar && dmar->length >= 38) optout = (((const uint8_t *)dmar)[37] >> 1) & 1;

    uint64_t base = rdmsr(MSR_APIC_BASE);
    const char *how;
    if (base & APIC_BASE_EXTD) {
        x2apic = 1; how = "x2APIC (enabled by firmware)";
    } else if (cpu_x2 && ENABLE_X2APIC_IF_SUPPORTED && !optout) {
        /* xAPIC -> x2APIC requires EN=1 first, then EN=1,EXTD=1 (SDM 10.12.5, Fig 10-27). */
        if (!(base & APIC_BASE_EN)) wrmsr(MSR_APIC_BASE, base | APIC_BASE_EN);
        wrmsr(MSR_APIC_BASE, base | APIC_BASE_EN | APIC_BASE_EXTD);
        x2apic = 1; how = "x2APIC";
    } else {
        if (!(base & APIC_BASE_EN)) wrmsr(MSR_APIC_BASE, base | APIC_BASE_EN);
        uint64_t phys = base & 0x000FFFFFFFFFF000ULL; /* what the CPU actually decodes */
        if (madt_lapic && madt_lapic != phys)
            kprintf("apic: MADT LAPIC address %lx != IA32_APIC_BASE %lx, using the MSR\n", madt_lapic, phys);
        lapic_mmio = vmm_map_mmio(phys, PAGE_SIZE);
        if (!lapic_mmio) { kprintf("apic: cannot map LAPIC\n"); return; }
        how = optout ? "xAPIC (DMAR x2APIC opt-out)" : cpu_x2 ? "xAPIC" : "xAPIC (CPU lacks x2APIC)";
    }
    bsp_apic_id = lapic_id();

    /* Mask every LVT before enabling; LINT0/1 are re-programmed only for MADT NMI entries.
     * With the 8259s masked and the IOAPIC in use, LINT0 (ExtINT virtual wire) stays masked. */
    uint32_t maxlvt = (lapic_read(LAPIC_REG_VERSION) >> 16) & 0xFF;
    lapic_write(LAPIC_REG_LVT_TIMER, LAPIC_LVT_MASKED);
    lapic_write(LAPIC_REG_LVT_LINT0, LAPIC_LVT_MASKED);
    lapic_write(LAPIC_REG_LVT_LINT1, LAPIC_LVT_MASKED);
    if (maxlvt >= 4) lapic_write(LAPIC_REG_LVT_PERF, LAPIC_LVT_MASKED);
    if (maxlvt >= 5) lapic_write(LAPIC_REG_LVT_THERM, LAPIC_LVT_MASKED);
    if (maxlvt >= 6) lapic_write(LAPIC_REG_LVT_CMCI, LAPIC_LVT_MASKED);

    irq_install(VEC_LAPIC_ERROR, lapic_error_irq, NULL);
    lapic_write(LAPIC_REG_LVT_ERROR, VEC_LAPIC_ERROR);
    lapic_write(LAPIC_REG_ESR, 0);
    lapic_write(LAPIC_REG_ESR, 0);
    lapic_write(LAPIC_REG_TPR, 0);
    /* SVR: software enable (bit 8) + spurious vector 0xFF (low nibble 1111 for P6 compat). */
    lapic_write(LAPIC_REG_SVR, (1u << 8) | VEC_SPURIOUS);
    lapic_on = 1;

    /* Our ACPI processor UID: the MADT entry whose APIC ID matches. */
    uint32_t my_uid = 0xFFFFFFFE;
    if (madt) {
        const uint8_t *m = (const uint8_t *)madt;
        for (uint32_t off = 44; off + 2 <= madt->length && m[off + 1] >= 2; off += m[off + 1]) {
            const uint8_t *e = m + off;
            if (e[0] == 0 && e[1] >= 8 && e[3] == bsp_apic_id) my_uid = e[2];
            if (e[0] == 9 && e[1] >= 16 && rd32(e + 4) == bsp_apic_id) my_uid = rd32(e + 12);
        }
    }
    int nmi_lints = 0;
    for (int i = 0; i < nlnmi; i++) {
        if (lnmis[i].uid != 0xFFFFFFFF && lnmis[i].uid != my_uid) continue;
        uint8_t lo = 0, lvl = 0;
        decode_inti(lnmis[i].flags, &lo, &lvl);
        /* NMI delivery is always edge-triggered (SDM 10.5.1); only polarity applies. */
        uint32_t lvt = (4u << 8) | (lo ? REDIR_ACTLOW : 0);
        if (lnmis[i].lint == 0) { lapic_write(LAPIC_REG_LVT_LINT0, lvt); nmi_lints++; }
        else if (lnmis[i].lint == 1) { lapic_write(LAPIC_REG_LVT_LINT1, lvt); nmi_lints++; }
    }

    /* IOAPICs: mask every pin. */
    for (int i = 0; i < nioapics; i++)
        for (uint32_t p = 0; p < ioapics[i].nredir; p++)
            ioapic_set_redir(ioapics[i].gsi_base + p, REDIR_MASKED, bsp_apic_id);
    /* IOAPIC NMI sources (MADT type 3). */
    if (madt) {
        const uint8_t *m = (const uint8_t *)madt;
        for (uint32_t off = 44; off + 2 <= madt->length && m[off + 1] >= 2; off += m[off + 1]) {
            const uint8_t *e = m + off;
            if (e[0] != 3 || e[1] < 8) continue;
            uint8_t lo = 0, lvl = 0;
            decode_inti(rd16(e + 2), &lo, &lvl);
            ioapic_set_redir(rd32(e + 4), REDIR_DM_NMI | (lo ? REDIR_ACTLOW : 0) | (lvl ? REDIR_LEVEL : 0), bsp_apic_id);
        }
    }
    if (x2apic && bsp_apic_id > 255)
        kprintf("apic: WARNING: APIC ID %u > 255, IOAPIC cannot target it without interrupt remapping\n", bsp_apic_id);

    kprintf("apic: %s, id %u, %d cpu(s) in MADT, %d LINT NMI, 8259 %s, %d ISA override(s)\n", how,
            bsp_apic_id, ncpus, nmi_lints, pcat_compat ? "masked" : "absent", niso);
    for (int i = 0; i < nioapics; i++)
        kprintf("apic: IOAPIC id %u at GSI %u-%u\n", ioapics[i].id, ioapics[i].gsi_base,
                ioapics[i].gsi_base + ioapics[i].nredir - 1);
}

/* ---- ISA IRQ API ---- */
static uint8_t isa_registered[16];

int irq_register_isa(uint8_t irq, irq_handler_t handler, void *ctx) {
    if (irq >= 16 || !handler || !lapic_on) return -1;
    struct isa_route *r = &isa[irq];
    if (!ioapic_for_gsi(r->gsi)) {
        kprintf("irq: ISA IRQ %u (GSI %u) has no IOAPIC\n", irq, r->gsi);
        return -1;
    }
    if (isa_registered[irq]) return -1;
    uint8_t vec = VEC_ISA_BASE + irq;
    isa_registered[irq] = 1;
    irq_install(vec, handler, ctx);
    uint32_t low = vec | (r->active_low ? REDIR_ACTLOW : 0) | (r->level ? REDIR_LEVEL : 0);
    ioapic_set_redir(r->gsi, low, bsp_apic_id); /* fixed delivery, physical dest, unmasked */
    kprintf("irq: ISA IRQ %u -> GSI %u vector 0x%x (%s, %s)\n", irq, r->gsi, vec,
            r->level ? "level" : "edge", r->active_low ? "active-low" : "active-high");
    return vec;
}

void irq_mask_isa(uint8_t irq)   { if (irq < 16) ioapic_set_mask(isa[irq].gsi, 1); }
void irq_unmask_isa(uint8_t irq) { if (irq < 16 && isa_registered[irq]) ioapic_set_mask(isa[irq].gsi, 0); }
