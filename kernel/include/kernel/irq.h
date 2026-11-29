/* CPU tables and interrupts. Implemented by KERNEL CORE (kernel/arch/x86_64/). */
#ifndef KERNEL_IRQ_H
#define KERNEL_IRQ_H
#include <stdint.h>

/* Register state pushed by the common interrupt stub (lowest address first). */
struct interrupt_frame {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
    uint64_t vector, error_code;
    uint64_t rip, cs, rflags, rsp, ss;
};

typedef void (*irq_handler_t)(struct interrupt_frame *frame, void *ctx);

void cpu_init(void);   /* GDT, TSS (with IST stacks for #DF/NMI/#MC), IDT, exception handlers */
void apic_init(void);  /* mask legacy PIC, enable LAPIC, set up IOAPIC(s) from the ACPI MADT */

/* Route a legacy ISA IRQ (0-15; e.g. 1 = PS/2 keyboard) through the IOAPIC, honouring MADT
 * interrupt source overrides, install the handler and unmask it. EOI is sent by the core
 * after the handler returns. Returns the vector (>= 32) or <0 on error. */
int irq_register_isa(uint8_t isa_irq, irq_handler_t handler, void *ctx);
/* Allocate a free vector and install a handler (for MSI / LAPIC-local sources). */
int irq_alloc_vector(irq_handler_t handler, void *ctx);
void irq_mask_isa(uint8_t isa_irq);
void irq_unmask_isa(uint8_t isa_irq);
#endif
