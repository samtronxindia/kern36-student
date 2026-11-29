/* Generic vector dispatch: a (handler, ctx) table indexed by vector, plus exception
 * reporting (register dump, decoded error code, frame-pointer backtrace). */
#include <kernel/core.h>
#include <kernel/io.h>
#include <kernel/irq.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/proc_internal.h>
#include <kernel/trace.h>

struct vec_entry { irq_handler_t handler; void *ctx; };
static struct vec_entry vectors[256];
static uint8_t unhandled_logged[256];

void irq_install(uint8_t vector, irq_handler_t h, void *ctx) {
    uint64_t f = irq_save();
    vectors[vector].ctx = ctx;
    vectors[vector].handler = h;
    irq_restore(f);
}

int irq_alloc_vector(irq_handler_t handler, void *ctx) {
    if (!handler) return -1;
    uint64_t f = irq_save();
    for (int v = VEC_DYN_FIRST; v <= VEC_DYN_LAST; v++) {
        if (!vectors[v].handler) {
            vectors[v].ctx = ctx;
            vectors[v].handler = handler;
            irq_restore(f);
            return v;
        }
    }
    irq_restore(f);
    return -1;
}

static void dispatch(struct interrupt_frame *f);

/* Called by isr_common (isr.S) for every interrupt and exception, with interrupts off.
 * The CPU got here through the IDT; if it was running user code (CPL 3 in the saved CS),
 * the gate switched it to ring 0 and to the kernel stack in TSS.RSP0 first. An interrupt
 * that arrives while the kernel is running is a ring 0 -> ring 0 entry. With tracing off
 * the hooks cost the one test of trace_on (docs/tracing.md). */
void interrupt_dispatch(struct interrupt_frame *f) {
    if (__builtin_expect(trace_on, 0)) {
        int traced = trace_intr_enter(f);
        uint32_t outer = trace_cur_irq;   /* who woke a process: this interrupt (trace_sched.c) */
        if ((f->vector & 0xFF) >= 32) trace_cur_irq = (uint32_t)(f->vector & 0xFF);
        dispatch(f);
        trace_cur_irq = outer;
        if (traced) trace_intr_exit(f);
        return;
    }
    dispatch(f);
}

static void dispatch(struct interrupt_frame *f) {
    uint64_t v = f->vector & 0xFF;

    if (v < 32) {
        /* Exceptions from user mode never panic: they become signals (kernel/proc/signal.c). */
        if (f->cs & 3) { user_exception(f); return; }
        /* A fault on the IRETQ back to user mode kills that process (signal.c). */
        if (kernel_exception_fixup(f)) return;
        /* Exceptions: a registered handler (e.g. a future #PF handler) takes precedence. */
        if (vectors[v].handler) vectors[v].handler(f, vectors[v].ctx);
        else exception_handler(f);
        return;
    }

    if (v >= VEC_PIC_BASE && v < VEC_PIC_BASE + 16) {
        /* The 8259s are fully masked, so the only thing that can arrive here is a
         * spurious IRQ7/IRQ15 (8259A datasheet: spurious on IR7, not latched in ISR; no
         * EOI for the slave-spurious case except the master's cascade EOI). Anything
         * else means the PIC was not masked; log once and EOI it. */
        unsigned irq = (unsigned)(v - VEC_PIC_BASE);
        if (irq == 7 || irq == 15) {
            outb(0x20, 0x0B); /* read master ISR */
            if (irq == 15) { outb(0xA0, 0x0B); if (!(inb(0xA0) & 0x80)) outb(0x20, 0x20); }
            return;
        }
        if (!unhandled_logged[v]) { unhandled_logged[v] = 1; kprintf("irq: unexpected legacy PIC irq %u\n", irq); }
        if (irq >= 8) outb(0xA0, 0x20);
        outb(0x20, 0x20);
        return;
    }

    if (v == VEC_SPURIOUS) return; /* LAPIC spurious: must NOT be EOI'd (SDM 10.9) */

    if (vectors[v].handler) {
        vectors[v].handler(f, vectors[v].ctx);
    } else if (unhandled_logged[v] < 3) {
        unhandled_logged[v]++;
        kprintf("irq: unhandled vector 0x%lx\n", v);
    }
    /* EOI after dispatch so level-triggered sources (cleared by the handler) do not
     * immediately re-fire. */
    if (lapic_ready()) lapic_eoi();
}
