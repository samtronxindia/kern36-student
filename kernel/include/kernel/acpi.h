/* ACPI table discovery. Implemented by KERNEL CORE (kernel/acpi/). */
#ifndef KERNEL_ACPI_H
#define KERNEL_ACPI_H
#include <stdint.h>

struct acpi_sdt_header {
    char signature[4];
    uint32_t length;
    uint8_t revision, checksum;
    char oem_id[6], oem_table_id[8];
    uint32_t oem_revision, creator_id, creator_revision;
} __attribute__((packed));

void acpi_init(uint64_t rsdp_phys); /* validates RSDP, walks XSDT (or RSDT), logs tables */
/* index selects among multiple tables with the same signature (0 = first). Returns an
 * HHDM/mapped virtual pointer to a checksum-validated table, or NULL. */
const struct acpi_sdt_header *acpi_find_table(const char *sig4, int index);

/* --- Additions (ACPI, milestone 5: the ACPICA interpreter; kernel/acpi/, docs/acpi.md). --- */
struct boot_info;
/* The whole AML side of ACPI behind one call: ACPICA tables, namespace (DSDT + SSDTs), ACPI
 * mode, _INI/_STA, the SCI, the EC, buttons, battery/AC/thermal, PCI interrupt routing.
 * Needs: heap, apic_init, timer_init, interrupts enabled, pci_init (PCI config access).
 * Call it from kmain right after pci_init() and before any driver that wants
 * irq_register_pci(). Never fails: on any problem it logs and leaves the kernel with the
 * static tables only. Command line: acpi=off | acpi=noaml | acpi=debug (comma-separated
 * combinations such as acpi=debug,noaml are accepted). */
void acpi_late_init(const struct boot_info *bi);
int acpi_aml_available(void);       /* 1 if the namespace is loaded and ACPI mode is on */
/* S5 soft-off / reset through ACPICA (_PTS, _GTS, SLP_TYP from \_S5, the FADT reset
 * register). Return only if that is impossible (acpi=off, no AML, firmware refused), so
 * the caller can fall back to its own method. Call with filesystems already synced. */
void acpi_power_off(void);
void acpi_reset(void);
/* Text for the k36_kinfo codes K36_KINFO_ACPI_* (<kernel/kinfo.h>): a kmalloc'ed,
 * NUL-terminated string whose length is stored in *len, or NULL with *err set to a
 * negative errno (-ENODATA: ACPI not available, -EINVAL: unknown code, -ENOMEM). */
char *acpi_kinfo(int what, unsigned long *len, long *err);
#endif
