/* PCI bus. Implemented by DRIVERS (kernel/drivers/pci.c). */
#ifndef KERNEL_PCI_H
#define KERNEL_PCI_H
#include <stdint.h>

struct pci_device {
    uint16_t segment;
    uint8_t bus, dev, func;
    uint16_t vendor_id, device_id;
    uint8_t class_code, subclass, prog_if, revision;
    uint8_t header_type, irq_line, irq_pin;
};

/* Enumerate all buses (ECAM via ACPI MCFG when available, else ports 0xCF8/0xCFC), log each
 * function with a human-readable class name. Returns number of functions found. */
int pci_init(void);
uint32_t pci_read32(const struct pci_device *d, uint16_t off);
uint16_t pci_read16(const struct pci_device *d, uint16_t off);
uint8_t  pci_read8(const struct pci_device *d, uint16_t off);
void pci_write32(const struct pci_device *d, uint16_t off, uint32_t v);
void pci_write16(const struct pci_device *d, uint16_t off, uint16_t v);
void pci_write8(const struct pci_device *d, uint16_t off, uint8_t v);
int pci_device_count(void);
const struct pci_device *pci_get_device(int index);
/* prog_if < 0 matches any. index selects among matches. NULL if none. */
const struct pci_device *pci_find_class(uint8_t class_code, uint8_t subclass, int prog_if, int index);
const struct pci_device *pci_find_id(uint16_t vendor, uint16_t device, int index);
/* Decode a memory or I/O BAR: returns base (phys or port), sets *size and *is_mmio. 0 if unused. */
uint64_t pci_bar(const struct pci_device *d, int bar, uint64_t *size, int *is_mmio);

/* Additions (drivers). At most PCI_MAX_DEVICES (256) functions are recorded. */
const char *pci_class_name(const struct pci_device *d);  /* e.g. "NVMe controller" */
const char *pci_vendor_name(uint16_t vendor_id);         /* NULL if not in the small table */
#endif
