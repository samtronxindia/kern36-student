/* PCI / PCI Express enumeration.
 *
 * Config space access:
 *   - ECAM (PCIe "enhanced configuration access mechanism", PCI Firmware Spec 3.2 4.1.2)
 *     using the regions listed in the ACPI MCFG table, mapped with vmm_map_mmio(). Gives
 *     the full 4 KiB extended config space and every PCI segment.
 *   - Fallback: configuration mechanism #1 on ports 0xCF8/0xCFC (PCI Local Bus 3.0 3.2.2.3.2),
 *     segment 0 only, first 256 bytes only. Used while the kernel core's ACPI/VMM code is
 *     not available (stubs), or if MCFG is missing.
 *
 * Enumeration is a depth-first walk from each root bus that follows PCI-to-PCI bridges
 * through their (firmware-assigned) secondary bus numbers, plus the legacy multi-host-bridge
 * convention (function N of 00:00 being host bridge for bus N). Because extra root buses
 * are really only described by ACPI _CRS (AML, which we cannot evaluate yet), a final sweep
 * probes every bus number in the segment's range that the walk did not reach. Bus numbers
 * are never reprogrammed: UEFI firmware has already assigned them.
 *
 * Results go into a static table (no heap): up to PCI_MAX_DEVICES functions.
 */
#include <kernel/pci.h>
#include <kernel/acpi.h>
#include <kernel/io.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <stdint.h>

/* vmm_map_mmio has no weak stub in kernel/stubs.c: reference it weakly and fall back to
 * port I/O while the VMM does not exist. */
extern void *vmm_map_mmio(uint64_t phys, size_t size) __attribute__((weak));

#define PCI_MAX_DEVICES 256
#define MAX_ECAM 8

static struct pci_device devs[PCI_MAX_DEVICES];
static int ndevs;
static int dropped;

static struct ecam_region {
    uint8_t *virt;
    uint64_t phys;
    uint16_t segment;
    uint8_t start_bus, end_bus;
} ecam[MAX_ECAM];
static int necam;
static int use_ports;

/* ------------------------------------------------------------------ config access */

static volatile uint8_t *ecam_addr(uint16_t seg, uint8_t bus, uint8_t dev, uint8_t fn, uint16_t off) {
    for (int i = 0; i < necam; i++) {
        struct ecam_region *r = &ecam[i];
        if (r->segment == seg && bus >= r->start_bus && bus <= r->end_bus)
            return r->virt + (((uint64_t)(bus - r->start_bus) << 20) | ((uint64_t)dev << 15) |
                              ((uint64_t)fn << 12) | (off & 0xFFF));
    }
    return 0;
}

static inline uint32_t port_addr(uint8_t bus, uint8_t dev, uint8_t fn, uint16_t off) {
    return 0x80000000u | ((uint32_t)bus << 16) | ((uint32_t)(dev & 31) << 11) |
           ((uint32_t)(fn & 7) << 8) | (off & 0xFC);
}

/* All accesses go through these: size 1, 2 or 4; off must be naturally aligned. */
static uint32_t cfg_read(uint16_t seg, uint8_t bus, uint8_t dev, uint8_t fn, uint16_t off, int size) {
    if (necam) {
        volatile uint8_t *a = ecam_addr(seg, bus, dev, fn, off);
        if (!a) return size == 4 ? 0xFFFFFFFFu : size == 2 ? 0xFFFF : 0xFF;
        if (size == 4) return *(volatile uint32_t *)a;
        if (size == 2) return *(volatile uint16_t *)a;
        return *a;
    }
    if (seg != 0 || off >= 256) return size == 4 ? 0xFFFFFFFFu : size == 2 ? 0xFFFF : 0xFF;
    uint64_t f = irq_save(); /* 0xCF8/0xCFC is a two-step access: keep it atomic */
    outl(0xCF8, port_addr(bus, dev, fn, off));
    uint32_t v;
    if (size == 4) v = inl(0xCFC);
    else if (size == 2) v = inw((uint16_t)(0xCFC + (off & 2)));
    else v = inb((uint16_t)(0xCFC + (off & 3)));
    irq_restore(f);
    return v;
}

static void cfg_write(uint16_t seg, uint8_t bus, uint8_t dev, uint8_t fn, uint16_t off, int size, uint32_t v) {
    if (necam) {
        volatile uint8_t *a = ecam_addr(seg, bus, dev, fn, off);
        if (!a) return;
        if (size == 4) *(volatile uint32_t *)a = v;
        else if (size == 2) *(volatile uint16_t *)a = (uint16_t)v;
        else *a = (uint8_t)v;
        return;
    }
    if (seg != 0 || off >= 256) return;
    uint64_t f = irq_save();
    outl(0xCF8, port_addr(bus, dev, fn, off));
    if (size == 4) outl(0xCFC, v);
    else if (size == 2) outw((uint16_t)(0xCFC + (off & 2)), (uint16_t)v);
    else outb((uint16_t)(0xCFC + (off & 3)), (uint8_t)v);
    irq_restore(f);
}

#define D(d) (d)->segment, (d)->bus, (d)->dev, (d)->func
uint32_t pci_read32(const struct pci_device *d, uint16_t off) { return cfg_read(D(d), off & ~3, 4); }
uint16_t pci_read16(const struct pci_device *d, uint16_t off) { return (uint16_t)cfg_read(D(d), off & ~1, 2); }
uint8_t pci_read8(const struct pci_device *d, uint16_t off) { return (uint8_t)cfg_read(D(d), off, 1); }
void pci_write32(const struct pci_device *d, uint16_t off, uint32_t v) { cfg_write(D(d), off & ~3, 4, v); }
void pci_write16(const struct pci_device *d, uint16_t off, uint16_t v) { cfg_write(D(d), off & ~1, 2, v); }
void pci_write8(const struct pci_device *d, uint16_t off, uint8_t v) { cfg_write(D(d), off, 1, v); }

/* ------------------------------------------------------------------ names */

static const struct { uint16_t id; const char *name; } vendors[] = {
    { 0x8086, "Intel" },       { 0x10DE, "Nvidia" },        { 0x10EC, "Realtek" },
    { 0x1022, "AMD" },         { 0x1002, "AMD/ATI" },       { 0x168C, "Qualcomm Atheros" },
    { 0x17CB, "Qualcomm" },    { 0x14C3, "MediaTek" },      { 0x144D, "Samsung" },
    { 0x1C5C, "SK hynix" },    { 0x15B7, "Western Digital" }, { 0x2646, "Kingston" },
    { 0x1344, "Micron" },      { 0x1AF4, "Red Hat (virtio)" }, { 0x1B36, "Red Hat (QEMU)" },
    { 0x1234, "QEMU/Bochs" },  { 0x14E4, "Broadcom" },      { 0x1987, "Phison" },
    { 0x1E0F, "KIOXIA" },      { 0x8087, "Intel" },
};

static const char *vendor_name(uint16_t v) {
    for (unsigned i = 0; i < sizeof vendors / sizeof vendors[0]; i++)
        if (vendors[i].id == v) return vendors[i].name;
    return 0;
}

/* prog_if 0xFFFF = any; subclass 0xFF entries are class-wide fallbacks. */
static const struct { uint8_t cls, sub; uint16_t pi; const char *name; } classes[] = {
    { 0x00, 0x01, 0xFFFF, "VGA-compatible unclassified device" },
    { 0x01, 0x00, 0xFFFF, "SCSI controller" },
    { 0x01, 0x01, 0xFFFF, "IDE controller" },
    { 0x01, 0x04, 0xFFFF, "RAID controller" },
    { 0x01, 0x05, 0xFFFF, "ATA controller" },
    { 0x01, 0x06, 0x01,   "SATA AHCI controller" },
    { 0x01, 0x06, 0xFFFF, "SATA controller" },
    { 0x01, 0x07, 0xFFFF, "SAS controller" },
    { 0x01, 0x08, 0x02,   "NVMe controller" },
    { 0x01, 0x08, 0xFFFF, "Non-volatile memory controller" },
    { 0x01, 0xFF, 0xFFFF, "Mass storage controller" },
    { 0x02, 0x00, 0xFFFF, "Ethernet controller" },
    { 0x02, 0x80, 0xFFFF, "Network controller (Wi-Fi/other)" },
    { 0x02, 0xFF, 0xFFFF, "Network controller" },
    { 0x03, 0x00, 0x00,   "VGA compatible controller" },
    { 0x03, 0x00, 0xFFFF, "Display controller (VGA class)" },
    { 0x03, 0x02, 0xFFFF, "3D controller" },
    { 0x03, 0xFF, 0xFFFF, "Display controller" },
    { 0x04, 0x00, 0xFFFF, "Multimedia video controller" },
    { 0x04, 0x01, 0xFFFF, "Multimedia audio controller" },
    { 0x04, 0x03, 0xFFFF, "High Definition Audio controller" },
    { 0x04, 0xFF, 0xFFFF, "Multimedia controller" },
    { 0x05, 0x00, 0xFFFF, "RAM memory" },
    { 0x05, 0xFF, 0xFFFF, "Memory controller" },
    { 0x06, 0x00, 0xFFFF, "Host bridge" },
    { 0x06, 0x01, 0xFFFF, "ISA/LPC bridge" },
    { 0x06, 0x04, 0xFFFF, "PCI-to-PCI bridge" },
    { 0x06, 0x09, 0xFFFF, "Semi-transparent PCI-to-PCI bridge" },
    { 0x06, 0xFF, 0xFFFF, "Bridge" },
    { 0x07, 0x00, 0xFFFF, "Serial controller" },
    { 0x07, 0xFF, 0xFFFF, "Communication controller" },
    { 0x08, 0x05, 0xFFFF, "SD host controller" },
    { 0x08, 0xFF, 0xFFFF, "System peripheral" },
    { 0x09, 0xFF, 0xFFFF, "Input device controller" },
    { 0x0B, 0xFF, 0xFFFF, "Processor" },
    { 0x0C, 0x03, 0x00,   "USB UHCI controller" },
    { 0x0C, 0x03, 0x10,   "USB OHCI controller" },
    { 0x0C, 0x03, 0x20,   "USB EHCI controller" },
    { 0x0C, 0x03, 0x30,   "USB xHCI controller" },
    { 0x0C, 0x03, 0x40,   "USB4 host controller" },
    { 0x0C, 0x03, 0xFFFF, "USB controller" },
    { 0x0C, 0x05, 0xFFFF, "SMBus controller" },
    { 0x0C, 0x80, 0xFFFF, "Serial bus controller (I2C/SPI/other)" },
    { 0x0C, 0xFF, 0xFFFF, "Serial bus controller" },
    { 0x0D, 0x11, 0xFFFF, "Bluetooth controller" },
    { 0x0D, 0xFF, 0xFFFF, "Wireless controller" },
    { 0x10, 0xFF, 0xFFFF, "Encryption controller" },
    { 0x11, 0xFF, 0xFFFF, "Signal processing controller" },
    { 0x12, 0xFF, 0xFFFF, "Processing accelerator" },
};

static const char *class_name(uint8_t cls, uint8_t sub, uint8_t pi) {
    for (unsigned i = 0; i < sizeof classes / sizeof classes[0]; i++)
        if (classes[i].cls == cls && classes[i].sub == sub && (classes[i].pi == 0xFFFF || classes[i].pi == pi))
            return classes[i].name;
    for (unsigned i = 0; i < sizeof classes / sizeof classes[0]; i++)
        if (classes[i].cls == cls && classes[i].sub == 0xFF) return classes[i].name;
    return "Unknown device";
}

static void fmt_bdf(char *buf, size_t cap, const struct pci_device *d) {
    if (d->segment)
        ksnprintf(buf, cap, "%04x:%02x:%02x.%x", d->segment, d->bus, d->dev, d->func);
    else
        ksnprintf(buf, cap, "%02x:%02x.%x", d->bus, d->dev, d->func);
}

static void fmt_size(char *buf, size_t cap, uint64_t sz) {
    if (sz >= (1ULL << 30) && !(sz & ((1ULL << 30) - 1))) ksnprintf(buf, cap, "%lu GiB", sz >> 30);
    else if (sz >= (1ULL << 20) && !(sz & ((1ULL << 20) - 1))) ksnprintf(buf, cap, "%lu MiB", sz >> 20);
    else if (sz >= 1024 && !(sz & 1023)) ksnprintf(buf, cap, "%lu KiB", sz >> 10);
    else ksnprintf(buf, cap, "%lu B", sz);
}

/* ------------------------------------------------------------------ BARs */

static int bar_count(const struct pci_device *d) {
    switch (d->header_type & 0x7F) {
    case 0: return 6;
    case 1: return 2;
    default: return 0; /* CardBus etc. */
    }
}

/* Is BAR `bar` the upper dword of a 64-bit memory BAR? */
static int bar_is_upper_half(const struct pci_device *d, int bar) {
    if (bar == 0) return 0;
    uint32_t prev = pci_read32(d, (uint16_t)(0x10 + (bar - 1) * 4));
    if (prev & 1) return 0;
    if (((prev >> 1) & 3) != 2) return 0;
    /* prev could itself be an upper half whose value merely looks like a 64-bit BAR. */
    return !bar_is_upper_half(d, bar - 1);
}

uint64_t pci_bar(const struct pci_device *d, int bar, uint64_t *size, int *is_mmio) {
    if (size) *size = 0;
    if (is_mmio) *is_mmio = 0;
    if (!d || bar < 0 || bar >= bar_count(d) || bar_is_upper_half(d, bar)) return 0;
    uint16_t off = (uint16_t)(0x10 + bar * 4);
    uint32_t lo = pci_read32(d, off);
    int io = lo & 1;
    int is64 = !io && ((lo >> 1) & 3) == 2;
    if (is64 && bar + 1 >= bar_count(d)) return 0; /* malformed */
    uint32_t hi = is64 ? pci_read32(d, (uint16_t)(off + 4)) : 0;

    /* Size by writing all ones and reading back the writable bits (PCI 3.0 6.2.5.1).
     * Decode is disabled meanwhile so the device never responds at a bogus address;
     * interrupts are off so nothing (e.g. console output to a framebuffer BAR) runs while
     * the BAR is in that state. */
    uint64_t fl = irq_save();
    uint16_t cmd = pci_read16(d, 0x04);
    pci_write16(d, 0x04, cmd & (uint16_t)~0x0003);
    pci_write32(d, off, 0xFFFFFFFFu);
    uint32_t mlo = pci_read32(d, off);
    pci_write32(d, off, lo);
    uint32_t mhi = 0xFFFFFFFFu;
    if (is64) {
        pci_write32(d, (uint16_t)(off + 4), 0xFFFFFFFFu);
        mhi = pci_read32(d, (uint16_t)(off + 4));
        pci_write32(d, (uint16_t)(off + 4), hi);
    }
    pci_write16(d, 0x04, cmd);
    irq_restore(fl);

    uint64_t base, mask;
    if (io) {
        base = lo & ~3u;
        mask = mlo & ~3u;
        if (!(mask & 0xFFFF0000u)) mask |= 0xFFFF0000u; /* upper 16 bits may be hardwired 0 */
        mask |= 0xFFFFFFFF00000000ULL;
    } else {
        base = ((uint64_t)hi << 32) | (lo & ~0xFu);
        mask = ((uint64_t)mhi << 32) | (mlo & ~0xFu);
    }
    if ((io && !(mlo & ~3u)) || (!io && !(mlo & ~0xFu) && (!is64 || !mhi)))
        return 0; /* BAR not implemented */
    if (size) *size = ~mask + 1;
    if (is_mmio) *is_mmio = !io;
    return base;
}

/* ------------------------------------------------------------------ enumeration */

static uint8_t bus_seen[MAX_ECAM > 0 ? MAX_ECAM : 1][256 / 8];

static int seg_slot(uint16_t seg) {
    for (int i = 0; i < necam; i++) if (ecam[i].segment == seg) return i;
    return 0;
}

static void log_device(const struct pci_device *d) {
    char bdf[16];
    fmt_bdf(bdf, sizeof bdf, d);
    const char *vn = vendor_name(d->vendor_id);
    kprintf("pci %s %04x:%04x class %02x.%02x.%02x %s%s%s%s\n", bdf, d->vendor_id, d->device_id,
            d->class_code, d->subclass, d->prog_if, class_name(d->class_code, d->subclass, d->prog_if),
            vn ? " (" : "", vn ? vn : "", vn ? ")" : "");
    for (int b = 0; b < bar_count(d); b++) {
        uint64_t sz; int mmio;
        uint32_t raw = pci_read32(d, (uint16_t)(0x10 + b * 4));
        uint64_t base = pci_bar(d, b, &sz, &mmio);
        if (!sz) continue;
        int is64 = mmio && ((raw >> 1) & 3) == 2;
        char s[24];
        fmt_size(s, sizeof s, sz);
        kprintf("        BAR%d %s%s %s %lx [%s]%s\n", b, mmio ? (is64 ? "mem64" : "mem32") : "io",
                mmio && (raw & 8) ? " pref" : "", mmio ? "at" : "port", base, s,
                base ? "" : " (unassigned)");
    }
    if (d->irq_pin)
        kprintf("        INT%c# line %u\n", 'A' + d->irq_pin - 1, d->irq_line);
}

static void scan_bus(uint16_t seg, uint8_t bus, int depth);

static void scan_function(uint16_t seg, uint8_t bus, uint8_t dev, uint8_t fn, int depth) {
    uint32_t id = cfg_read(seg, bus, dev, fn, 0x00, 4);
    if ((id & 0xFFFF) == 0xFFFF) return;
    uint32_t cls = cfg_read(seg, bus, dev, fn, 0x08, 4);
    struct pci_device d = {
        .segment = seg, .bus = bus, .dev = dev, .func = fn,
        .vendor_id = (uint16_t)id, .device_id = (uint16_t)(id >> 16),
        .revision = (uint8_t)cls, .prog_if = (uint8_t)(cls >> 8),
        .subclass = (uint8_t)(cls >> 16), .class_code = (uint8_t)(cls >> 24),
        .header_type = (uint8_t)cfg_read(seg, bus, dev, fn, 0x0E, 1),
        .irq_line = (uint8_t)cfg_read(seg, bus, dev, fn, 0x3C, 1),
        .irq_pin = (uint8_t)cfg_read(seg, bus, dev, fn, 0x3D, 1),
    };
    if (ndevs < PCI_MAX_DEVICES) {
        devs[ndevs++] = d;
        log_device(&devs[ndevs - 1]);
    } else {
        dropped++;
    }
    /* PCI-to-PCI (and semi-transparent) bridges: header type 1. Follow the secondary bus
     * that firmware assigned (PCI-to-PCI Bridge Arch. 1.2 3.2.5.3). */
    if ((d.header_type & 0x7F) == 1 && d.class_code == 0x06 && (d.subclass == 0x04 || d.subclass == 0x09)) {
        uint8_t sec = (uint8_t)cfg_read(seg, bus, dev, fn, 0x19, 1);
        uint8_t sub = (uint8_t)cfg_read(seg, bus, dev, fn, 0x1A, 1);
        if (sec == 0 || sec <= bus) {
            kprintf("        bridge: secondary bus not configured (%u), skipped\n", sec);
        } else {
            kprintf("        bridge -> bus %02x..%02x\n", sec, sub);
            scan_bus(seg, sec, depth + 1);
        }
    }
}

static void scan_bus(uint16_t seg, uint8_t bus, int depth) {
    uint8_t *seen = bus_seen[seg_slot(seg)];
    if (seen[bus / 8] & (1 << (bus % 8))) return;
    if (depth > 32) return; /* malformed topology guard */
    seen[bus / 8] |= (uint8_t)(1 << (bus % 8));
    for (uint8_t dev = 0; dev < 32; dev++) {
        if ((cfg_read(seg, bus, dev, 0, 0x00, 2) & 0xFFFF) == 0xFFFF) continue;
        uint8_t ht = (uint8_t)cfg_read(seg, bus, dev, 0, 0x0E, 1);
        int nfn = (ht & 0x80) ? 8 : 1;
        for (uint8_t fn = 0; fn < nfn; fn++) scan_function(seg, bus, dev, fn, depth);
    }
}

static int bus_has_devices(uint16_t seg, uint8_t bus) {
    for (uint8_t dev = 0; dev < 32; dev++)
        if ((cfg_read(seg, bus, dev, 0, 0x00, 2) & 0xFFFF) != 0xFFFF) return 1;
    return 0;
}

static void scan_segment(uint16_t seg, uint8_t start, uint8_t end) {
    scan_bus(seg, start, 0);
    /* Legacy convention: if 00:00.0 is multi-function, function N (a host bridge) owns
     * root bus N. */
    if (start == 0 && (cfg_read(seg, 0, 0, 0, 0x0E, 1) & 0x80)) {
        for (uint8_t fn = 1; fn < 8; fn++) {
            uint32_t id = cfg_read(seg, 0, 0, fn, 0x00, 4);
            if ((id & 0xFFFF) == 0xFFFF) continue;
            if ((cfg_read(seg, 0, 0, fn, 0x08, 4) >> 16) == 0x0600) scan_bus(seg, fn, 0);
        }
    }
    /* Sweep for root buses the walk could not reach (described only in ACPI _CRS). */
    uint8_t *seen = bus_seen[seg_slot(seg)];
    for (unsigned b = start; b <= end; b++) {
        if (seen[b / 8] & (1 << (b % 8))) continue;
        if (!bus_has_devices(seg, (uint8_t)b)) continue;
        kprintf("pci: devices on bus %02x not reachable from bus %02x (extra root bus)\n", b, start);
        scan_bus(seg, (uint8_t)b, 0);
    }
}

/* ACPI MCFG (PCI Firmware Spec 3.2 4.1.2): header, 8 reserved bytes, then 16-byte entries. */
struct mcfg_entry {
    uint64_t base;
    uint16_t segment;
    uint8_t start_bus, end_bus;
    uint32_t reserved;
} __attribute__((packed));

static void setup_ecam(void) {
    const struct acpi_sdt_header *mcfg = acpi_find_table("MCFG", 0);
    if (!mcfg) { kprintf("pci: no ACPI MCFG table, using port I/O config access\n"); return; }
    if (!vmm_map_mmio) { kprintf("pci: MCFG found but no vmm_map_mmio yet, using port I/O\n"); return; }
    uint32_t n = (mcfg->length - 44) / sizeof(struct mcfg_entry);
    const struct mcfg_entry *e = (const struct mcfg_entry *)((const uint8_t *)mcfg + 44);
    for (uint32_t i = 0; i < n && necam < MAX_ECAM; i++) {
        if (e[i].end_bus < e[i].start_bus) continue;
        /* The MCFG base corresponds to bus 0 of the segment even when start_bus > 0. */
        uint64_t phys = e[i].base + ((uint64_t)e[i].start_bus << 20);
        size_t size = (size_t)(e[i].end_bus - e[i].start_bus + 1) << 20;
        void *v = vmm_map_mmio(phys, size);
        if (!v) { kprintf("pci: failed to map ECAM %lx, skipping\n", phys); continue; }
        ecam[necam++] = (struct ecam_region){ v, phys, e[i].segment, e[i].start_bus, e[i].end_bus };
        kprintf("pci: ECAM segment %u buses %02x-%02x at phys %lx\n", e[i].segment,
                e[i].start_bus, e[i].end_bus, phys);
    }
}

static int legacy_ports_work(void) {
    /* Mechanism #1 probe: bit 31 of 0xCF8 reads back as written. */
    uint64_t f = irq_save();
    uint32_t old = inl(0xCF8);
    outl(0xCF8, 0x80000000u);
    uint32_t v = inl(0xCF8);
    outl(0xCF8, old);
    irq_restore(f);
    return v == 0x80000000u;
}

/* ------------------------------------------------------------------ summary */

static void summary_line(const char *what, uint8_t cls, uint8_t sub, int pi) {
    char line[200];
    int pos = ksnprintf(line, sizeof line, "pci:   %-9s", what);
    int found = 0;
    for (int i = 0; i < ndevs && pos < (int)sizeof line - 40; i++) {
        const struct pci_device *d = &devs[i];
        if (d->class_code != cls || (sub != 0xFF && d->subclass != sub) || (pi >= 0 && d->prog_if != pi))
            continue;
        char bdf[16];
        fmt_bdf(bdf, sizeof bdf, d);
        const char *vn = vendor_name(d->vendor_id);
        pos += ksnprintf(line + pos, sizeof line - (size_t)pos, "%s%s %04x:%04x%s%s", found ? ", " : " ",
                         bdf, d->vendor_id, d->device_id, vn ? " " : "", vn ? vn : "");
        found++;
    }
    if (!found) ksnprintf(line + pos, sizeof line - (size_t)pos, " none found");
    kprintf("%s\n", line);
}

static void hardware_summary(void) {
    kprintf("pci: --- Nitro 5 hardware summary (candidates for the next drivers) ---\n");
    summary_line("NVMe", 0x01, 0x08, 0x02);
    summary_line("AHCI", 0x01, 0x06, 0x01);
    summary_line("Ethernet", 0x02, 0x00, -1);
    summary_line("Wi-Fi", 0x02, 0x80, -1);
    summary_line("xHCI", 0x0C, 0x03, 0x30);
    summary_line("display", 0x03, 0xFF, -1);
    summary_line("audio", 0x04, 0xFF, -1);
    int igpu = 0, dgpu = 0;
    for (int i = 0; i < ndevs; i++) {
        if (devs[i].class_code != 0x03) continue;
        if (devs[i].vendor_id == 0x8086) igpu = 1;
        if (devs[i].vendor_id == 0x10DE) dgpu = 1;
    }
    kprintf("pci:   GPUs: Intel iGPU %s, Nvidia dGPU %s\n", igpu ? "present" : "not found",
            dgpu ? "present" : "not found (absent, or powered down/hidden by firmware)");
}

/* ------------------------------------------------------------------ public */

int pci_init(void) {
    setup_ecam();
    if (!necam) {
        if (!legacy_ports_work()) {
            kprintf("pci: no ECAM and config mechanism #1 does not respond: no PCI\n");
            return 0;
        }
        use_ports = 1;
    }
    if (necam) {
        for (int i = 0; i < necam; i++) scan_segment(ecam[i].segment, ecam[i].start_bus, ecam[i].end_bus);
    } else {
        scan_segment(0, 0, 255);
    }
    if (dropped) kprintf("pci: device table full, %d functions not recorded\n", dropped);
    kprintf("pci: %d functions found (%s config access)\n", ndevs, use_ports ? "port 0xCF8" : "ECAM");
    hardware_summary();
    return ndevs;
}

int pci_device_count(void) { return ndevs; }

const struct pci_device *pci_get_device(int index) {
    return index >= 0 && index < ndevs ? &devs[index] : 0;
}

const struct pci_device *pci_find_class(uint8_t class_code, uint8_t subclass, int prog_if, int index) {
    for (int i = 0; i < ndevs; i++) {
        const struct pci_device *d = &devs[i];
        if (d->class_code == class_code && d->subclass == subclass &&
            (prog_if < 0 || d->prog_if == prog_if) && index-- == 0)
            return d;
    }
    return 0;
}

const struct pci_device *pci_find_id(uint16_t vendor, uint16_t device, int index) {
    for (int i = 0; i < ndevs; i++)
        if (devs[i].vendor_id == vendor && devs[i].device_id == device && index-- == 0)
            return &devs[i];
    return 0;
}

const char *pci_class_name(const struct pci_device *d) {
    return d ? class_name(d->class_code, d->subclass, d->prog_if) : "";
}

const char *pci_vendor_name(uint16_t vendor_id) { return vendor_name(vendor_id); }
