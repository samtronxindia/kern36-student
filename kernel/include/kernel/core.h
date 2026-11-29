/* Kernel-core internal interfaces (CPU, interrupts, APIC, timer, mm, ACPI).
 * Owned by KERNEL CORE. Other subsystems should use irq.h / mm.h / acpi.h / timer.h;
 * this header is for glue between the core's own files. */
#ifndef KERNEL_CORE_H
#define KERNEL_CORE_H
#include <stddef.h>
#include <stdint.h>
#include <kernel/irq.h>

/* Set to 0 to compile out the boot-time self-tests in pmm/vmm/heap/timer. */
#define CORE_SELFTEST 1

/* ---- GDT selectors. Order chosen so SYSCALL/SYSRET work later:
 * STAR[47:32]=KERNEL_CS (SS=+8), STAR[63:48]=0x10|3 (user SS=0x18|3, user CS=0x20|3). */
#define GDT_KERNEL_CS 0x08
#define GDT_KERNEL_DS 0x10
#define GDT_USER_DS   0x18
#define GDT_USER_CS   0x20
#define GDT_TSS       0x28

/* ---- Interrupt vector map. */
#define VEC_PIC_BASE    0x20 /* 0x20-0x2F: legacy 8259 (remapped, masked; only spurious) */
#define VEC_ISA_BASE    0x30 /* 0x30-0x3F: ISA IRQ n via IOAPIC -> 0x30+n */
#define VEC_DYN_FIRST   0x40 /* 0x40-0xEF: irq_alloc_vector */
#define VEC_DYN_LAST    0xEF
#define VEC_LAPIC_TIMER 0xF0
#define VEC_LAPIC_ERROR 0xFE
#define VEC_SPURIOUS    0xFF

/* IST slots in the TSS (1-based as used in IDT gate descriptors). */
#define IST_DF  1
#define IST_NMI 2
#define IST_MC  3

/* interrupt.c */
void irq_install(uint8_t vector, irq_handler_t h, void *ctx); /* raw vector table entry */
void interrupt_dispatch(struct interrupt_frame *f);            /* called from isr.S */
void exception_handler(struct interrupt_frame *f);             /* exceptions.c */
void backtrace_from(uint64_t rip, uint64_t rbp);

/* cpu.c: guard pages (unmapped by vmm_init) below the boot and IST stacks. */
size_t cpu_stack_guards(const uint64_t **out);
extern char isr_stub_table[]; /* isr.S: 256 stubs, 16 bytes apart */
void gdt_reload_segments(uint16_t cs, uint16_t ds); /* isr.S */

/* apic.c */
void lapic_eoi(void);
int  lapic_ready(void);
uint32_t lapic_read(uint32_t reg);
void lapic_write(uint32_t reg, uint32_t val);
uint32_t lapic_id(void);
int  lapic_is_x2apic(void);
#define LAPIC_REG_ID       0x020
#define LAPIC_REG_VERSION  0x030
#define LAPIC_REG_TPR      0x080
#define LAPIC_REG_EOI      0x0B0
#define LAPIC_REG_SVR      0x0F0
#define LAPIC_REG_ISR0     0x100
#define LAPIC_REG_IRR0     0x200
#define LAPIC_REG_ESR      0x280
#define LAPIC_REG_LVT_CMCI 0x2F0
#define LAPIC_REG_LVT_TIMER 0x320
#define LAPIC_REG_LVT_THERM 0x330
#define LAPIC_REG_LVT_PERF 0x340
#define LAPIC_REG_LVT_LINT0 0x350
#define LAPIC_REG_LVT_LINT1 0x360
#define LAPIC_REG_LVT_ERROR 0x370
#define LAPIC_REG_TIMER_INIT 0x380
#define LAPIC_REG_TIMER_CUR  0x390
#define LAPIC_REG_TIMER_DIV  0x3E0
#define LAPIC_LVT_MASKED   (1u << 16)

/* acpi.c: map a physical range for reading (HHDM if covered, else a fresh mapping). */
void *acpi_map(uint64_t phys, size_t len);

/* Generic CR access. */
static inline uint64_t read_cr0(void) { uint64_t v; __asm__ volatile("mov %%cr0, %0" : "=r"(v)); return v; }
static inline uint64_t read_cr4(void) { uint64_t v; __asm__ volatile("mov %%cr4, %0" : "=r"(v)); return v; }
static inline void write_cr4(uint64_t v) { __asm__ volatile("mov %0, %%cr4" : : "r"(v) : "memory"); }

#endif
