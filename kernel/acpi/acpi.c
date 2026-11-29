/* ACPI table discovery (ACPI 6.5 spec, ch. 5.2). Validates the RSDP, walks the XSDT
 * (preferred) or RSDT, checksums every table and keeps a list for acpi_find_table.
 * Tables may live anywhere in physical memory (ACPI reclaim/NVS/reserved, possibly above
 * 4 GiB): acpi_map uses the HHDM when it covers the range, else creates a mapping. */
#include <kernel/acpi.h>
#include <kernel/core.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/string.h>
#include "acpi_internal.h"

struct rsdp {
    char signature[8];  /* "RSD PTR " */
    uint8_t checksum;   /* over the first 20 bytes */
    char oem_id[6];
    uint8_t revision;   /* 0 = ACPI 1.0 (20-byte RSDP), 2 = ACPI 2.0+ */
    uint32_t rsdt_addr;
    uint32_t length;    /* rev >= 2 */
    uint64_t xsdt_addr;
    uint8_t ext_checksum; /* over `length` bytes */
    uint8_t reserved[3];
} __attribute__((packed));

#define MAX_TABLES 64
static const struct acpi_sdt_header *tables[MAX_TABLES];
static int ntables;

static uint8_t sum8(const void *p, size_t n) {
    const uint8_t *b = p; uint8_t s = 0;
    while (n--) s += *b++;
    return s;
}

void *acpi_map(uint64_t phys, size_t len) {
    if (!phys || !len) return NULL;
    if (phys + len <= vmm_hhdm_limit() && phys + len > phys) return phys_to_virt(phys);
    /* Outside the HHDM: map read-only, write-back (ACPI tables are ordinary memory). */
    return vmm_map_phys(phys, len, VMM_NX);
}

/* Map a table, validating length and checksum. NULL if bad. */
static const struct acpi_sdt_header *map_table(uint64_t phys, char why[5]) {
    const struct acpi_sdt_header *h = acpi_map(phys, sizeof *h);
    memcpy(why, "????", 5);
    if (!h) return NULL;
    memcpy(why, h->signature, 4);
    if (h->length < sizeof *h || h->length > (16u << 20)) return NULL;
    h = acpi_map(phys, h->length);
    if (!h || sum8(h, h->length) != 0) return NULL;
    return h;
}

static void add_table(const struct acpi_sdt_header *h) {
    if (ntables < MAX_TABLES) tables[ntables++] = h;
}

/* The bootloader's RSDP, for ACPICA (AcpiOsGetRootPointer in osl.c). */
static uint64_t saved_rsdp;
uint64_t acpi_rsdp_phys(void) { return saved_rsdp; }

void acpi_init(uint64_t rsdp_phys) {
    saved_rsdp = rsdp_phys;
    if (!rsdp_phys) { kprintf("acpi: no RSDP from bootloader, ACPI unavailable\n"); return; }
    const struct rsdp *r = acpi_map(rsdp_phys, sizeof(struct rsdp));
    if (!r || memcmp(r->signature, "RSD PTR ", 8) != 0 || sum8(r, 20) != 0) {
        kprintf("acpi: RSDP at %lx invalid (signature/checksum)\n", rsdp_phys);
        return;
    }
    int xsdt_ok = r->revision >= 2 && r->length >= sizeof(struct rsdp) && r->length < 4096 &&
                  sum8(acpi_map(rsdp_phys, r->length), r->length) == 0 && r->xsdt_addr;
    if (r->revision >= 2 && !xsdt_ok) kprintf("acpi: RSDP extended checksum/XSDT bad, trying RSDT\n");

    const struct acpi_sdt_header *root = NULL;
    int entry_size = 0;
    char sig[5];
    if (xsdt_ok) {
        root = map_table(r->xsdt_addr, sig);
        if (root && memcmp(root->signature, "XSDT", 4) == 0) entry_size = 8;
        else { kprintf("acpi: XSDT at %lx invalid, falling back to RSDT\n", r->xsdt_addr); root = NULL; }
    }
    if (!root && r->rsdt_addr) {
        root = map_table(r->rsdt_addr, sig);
        if (root && memcmp(root->signature, "RSDT", 4) == 0) entry_size = 4;
        else root = NULL;
    }
    if (!root) { kprintf("acpi: no valid XSDT or RSDT, ACPI unavailable\n"); return; }

    char line[400]; int pos = 0;
    size_t n = (root->length - sizeof *root) / entry_size;
    const uint8_t *ent = (const uint8_t *)(root + 1);
    for (size_t i = 0; i < n; i++) {
        uint64_t phys = 0;
        memcpy(&phys, ent + i * entry_size, entry_size); /* entries are unaligned in XSDT */
        const struct acpi_sdt_header *t = map_table(phys, sig);
        if (!t) {
            if (pos < (int)sizeof line) pos += ksnprintf(line + pos, sizeof line - pos, " %s(BAD)", sig);
            continue;
        }
        add_table(t);
        if (pos < (int)sizeof line) pos += ksnprintf(line + pos, sizeof line - pos, " %.4s", t->signature);

        /* The DSDT (and FACS) are not in the root table; reach the DSDT via the FADT,
         * preferring X_DSDT (offset 140, ACPI 2.0+) over the 32-bit DSDT (offset 40). */
        if (memcmp(t->signature, "FACP", 4) == 0) {
            const uint8_t *fadt = (const uint8_t *)t;
            uint64_t dsdt = 0;
            if (t->length >= 148) memcpy(&dsdt, fadt + 140, 8);
            if (!dsdt && t->length >= 44) { uint32_t d32; memcpy(&d32, fadt + 40, 4); dsdt = d32; }
            const struct acpi_sdt_header *d = dsdt ? map_table(dsdt, sig) : NULL;
            if (d) { add_table(d); if (pos < (int)sizeof line) pos += ksnprintf(line + pos, sizeof line - pos, " DSDT"); }
            else if (dsdt) kprintf("acpi: DSDT at %lx failed checksum\n", dsdt);
        }
    }
    kprintf("acpi: RSDP rev %u OEM '%.6s', %s at %lx, %d tables:%s\n", r->revision, r->oem_id,
            entry_size == 8 ? "XSDT" : "RSDT", entry_size == 8 ? r->xsdt_addr : (uint64_t)r->rsdt_addr,
            ntables, line);
}

const struct acpi_sdt_header *acpi_find_table(const char *sig4, int index) {
    if (!sig4) return NULL;
    for (int i = 0; i < ntables; i++)
        if (memcmp(tables[i]->signature, sig4, 4) == 0 && index-- == 0) return tables[i];
    return NULL;
}
