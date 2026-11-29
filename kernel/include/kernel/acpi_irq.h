/* PCI INTx interrupt routing through ACPI (_PRT). Implemented by ACPI (kernel/acpi/pci_irq.c,
 * docs/acpi.md "How an interrupt gets routed"). Owned by the ACPI engineer.
 *
 * Drivers that may be built without the ACPI code can declare the function weak and test
 * it before use:
 *     int irq_register_pci(const struct pci_device *, irq_handler_t, void *) __attribute__((weak));
 *     if (irq_register_pci && irq_register_pci(dev, h, ctx) >= 0) ... else poll ... */
#ifndef KERNEL_ACPI_IRQ_H
#define KERNEL_ACPI_IRQ_H
#include <stdint.h>
#include <kernel/irq.h>
#include <kernel/pci.h>

/* Route dev's INTx pin (config register 0x3D) to a GSI via the ACPI _PRT of its root
 * bridge (through PCI-to-PCI bridges: the bridge's own _PRT, else the standard swizzle,
 * PCI-to-PCI Bridge spec 1.2 9.1), program the IOAPIC with the trigger mode and polarity
 * from the _PRT / link device, install handler and unmask. The line may be shared with
 * other devices (level-triggered): every handler on the line is called on each interrupt,
 * so a handler must check its own device's status register, clear its interrupt cause
 * before returning, and return quickly; the core sends one EOI after all handlers ran.
 * Interrupt delivery may be masked later if the line storms (logged); keep a polling
 * fallback. Callable after acpi_late_init(), from process context (not from interrupt
 * handlers). Returns the CPU vector (>= 0x40) or a negative errno:
 *   -ENODEV  no ACPI routing (acpi=off/noaml, AML failed) or the device has no INTx pin
 *   -ENOENT  the _PRT has no entry for the device (logged)
 *   -EIO     the IOAPIC line could not be programmed (logged)
 * A boot log line "acpi: route 00:03.0 INTA -> GSI 22 (level, active-high) via ..." is
 * printed for every routed device. */
int irq_register_pci(const struct pci_device *dev, irq_handler_t handler, void *ctx);
/* Remove a handler registered with irq_register_pci (the line is masked if it was the
 * last one). 0 or -ENOENT. */
int irq_unregister_pci(const struct pci_device *dev, irq_handler_t handler, void *ctx);
/* Only look up the route (no IOAPIC change). 0 on success. */
int acpi_pci_route(const struct pci_device *dev, uint32_t *gsi, int *level, int *active_low);
#endif
