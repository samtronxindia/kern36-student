/* GDT, TSS and IDT setup (Intel SDM Vol. 3A ch. 3, 6.14, 7.7). */
#include <kernel/core.h>
#include <kernel/io.h>
#include <kernel/irq.h>
#include <kernel/printk.h>
#include <kernel/proc_internal.h>
#include <kernel/string.h>

/* 64-bit TSS (SDM Vol. 3A 7.7, Figure 7-11). */
struct tss64 {
    uint32_t reserved0;
    uint64_t rsp[3];
    uint64_t reserved1;
    uint64_t ist[7];
    uint64_t reserved2;
    uint16_t reserved3;
    uint16_t iomap_base;
} __attribute__((packed));

struct idt_gate {
    uint16_t off_lo, selector;
    uint8_t ist, type_attr;
    uint16_t off_mid;
    uint32_t off_hi, reserved;
} __attribute__((packed));

struct desc_ptr { uint16_t limit; uint64_t base; } __attribute__((packed));

#define IST_STACK_SIZE (16 * 1024)
/* Each IST stack sits above an unmapped guard page (see vmm_init). */
struct guarded_stack {
    uint8_t guard[4096];
    uint8_t stack[IST_STACK_SIZE];
} __attribute__((aligned(4096)));

static struct guarded_stack ist_stacks[3];
static struct tss64 tss __attribute__((aligned(16)));
static uint64_t gdt[7] __attribute__((aligned(16)));
static struct idt_gate idt[256] __attribute__((aligned(16)));

extern char boot_stack_guard[], boot_stack_top[];

/* Process core: the kernel stack used when the CPU enters the kernel from user mode, both
 * by interrupts/exceptions (TSS.RSP0, SDM 6.14.4) and by the `syscall` instruction
 * (syscall_kstack_top, read by syscall_entry in uentry.S). */
extern uint64_t syscall_kstack_top;
void cpu_set_kernel_stack(uint64_t top) {
    tss.rsp[0] = top;
    syscall_kstack_top = top;
}

size_t cpu_stack_guards(const uint64_t **out) {
    static uint64_t guards[4];
    guards[0] = (uint64_t)boot_stack_guard;
    for (int i = 0; i < 3; i++) guards[i + 1] = (uint64_t)ist_stacks[i].guard;
    *out = guards;
    return 4;
}

/* Code/data descriptor: in long mode base/limit are ignored for CS/DS/ES/SS (SDM 3.4.5);
 * set limit 0xFFFFF + G anyway so the descriptors look sane to tools. */
static uint64_t seg_desc(int code, int dpl) {
    uint64_t d = 0xFFFFULL | (0xFULL << 48);  /* limit */
    d |= 1ULL << 44;                          /* S: code/data */
    d |= 1ULL << 47;                          /* P */
    d |= (uint64_t)dpl << 45;
    d |= 1ULL << 41;                          /* readable (code) / writable (data) */
    if (code) d |= (1ULL << 43) | (1ULL << 53); /* executable, L (64-bit) */
    else      d |= 1ULL << 54;                /* D/B: 32-bit stack ops for data */
    d |= 1ULL << 55;                          /* G */
    return d;
}

static void set_gate(int vec, uint64_t handler, int ist) {
    struct idt_gate *g = &idt[vec];
    g->off_lo = handler & 0xFFFF;
    g->off_mid = (handler >> 16) & 0xFFFF;
    g->off_hi = handler >> 32;
    g->selector = GDT_KERNEL_CS;
    g->ist = ist & 7;
    /* P=1, DPL=0, type 0xE = 64-bit interrupt gate (IF cleared on entry). #BP gets DPL 3
     * so a future user-mode int3 traps instead of #GP. */
    g->type_attr = 0x8E | (vec == 3 ? 0x60 : 0);
    g->reserved = 0;
}

void cpu_init(void) {
    /* GDT */
    gdt[0] = 0;
    gdt[GDT_KERNEL_CS / 8] = seg_desc(1, 0);
    gdt[GDT_KERNEL_DS / 8] = seg_desc(0, 0);
    gdt[GDT_USER_DS / 8]   = seg_desc(0, 3);
    gdt[GDT_USER_CS / 8]   = seg_desc(1, 3);

    /* TSS: RSP0 is the boot stack (no user mode yet); IST stacks for #DF, NMI, #MC so
     * these run on a known-good stack even if the faulting stack is corrupt/overflowed. */
    memset(&tss, 0, sizeof tss);
    tss.rsp[0] = (uint64_t)boot_stack_top;
    tss.ist[IST_DF - 1]  = (uint64_t)(ist_stacks[0].stack + IST_STACK_SIZE);
    tss.ist[IST_NMI - 1] = (uint64_t)(ist_stacks[1].stack + IST_STACK_SIZE);
    tss.ist[IST_MC - 1]  = (uint64_t)(ist_stacks[2].stack + IST_STACK_SIZE);
    tss.iomap_base = sizeof tss; /* no I/O bitmap: limit < iomap_base */

    /* 16-byte system descriptor, type 0x9 = available 64-bit TSS (SDM 7.2.3). */
    uint64_t base = (uint64_t)&tss, limit = sizeof tss - 1;
    gdt[GDT_TSS / 8] = (limit & 0xFFFF) | ((base & 0xFFFFFF) << 16) | (0x9ULL << 40) |
                       (1ULL << 47) | (((limit >> 16) & 0xF) << 48) |
                       (((base >> 24) & 0xFF) << 56);
    gdt[GDT_TSS / 8 + 1] = base >> 32;

    struct desc_ptr gp = { sizeof gdt - 1, (uint64_t)gdt };
    __asm__ volatile("lgdt %0" : : "m"(gp) : "memory");
    gdt_reload_segments(GDT_KERNEL_CS, GDT_KERNEL_DS);
    __asm__ volatile("ltr %w0" : : "r"((uint16_t)GDT_TSS));

    /* IDT: all 256 vectors point at the common stubs; dispatch happens in C. */
    for (int v = 0; v < 256; v++) {
        int ist = 0;
        if (v == 8) ist = IST_DF;
        else if (v == 2) ist = IST_NMI;
        else if (v == 18) ist = IST_MC;
        set_gate(v, (uint64_t)isr_stub_table + 16 * (uint64_t)v, ist);
    }
    struct desc_ptr ip = { sizeof idt - 1, (uint64_t)idt };
    __asm__ volatile("lidt %0" : : "m"(ip) : "memory");

    kprintf("cpu: GDT/TSS/IDT loaded (IST: #DF=%d NMI=%d #MC=%d)\n", IST_DF, IST_NMI, IST_MC);
}
