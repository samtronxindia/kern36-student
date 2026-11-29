/* CPU exception reporting (Intel SDM Vol. 3A 6.15). */
#include <kernel/core.h>
#include <kernel/io.h>
#include <kernel/mm.h>
#include <kernel/printk.h>

static const char *const exc_names[32] = {
    "#DE divide error", "#DB debug", "NMI", "#BP breakpoint", "#OF overflow",
    "#BR bound range", "#UD invalid opcode", "#NM device not available", "#DF double fault",
    "coprocessor segment overrun", "#TS invalid TSS", "#NP segment not present",
    "#SS stack fault", "#GP general protection", "#PF page fault", "reserved(15)",
    "#MF x87 FP error", "#AC alignment check", "#MC machine check", "#XM SIMD FP",
    "#VE virtualization", "#CP control protection", "reserved(22)", "reserved(23)",
    "reserved(24)", "reserved(25)", "reserved(26)", "reserved(27)", "#HV hypervisor injection",
    "#VC VMM communication", "#SX security", "reserved(31)",
};

/* Only dereference addresses that are canonical kernel-half, 8-aligned and mapped in the
 * live page tables, so a corrupt RBP chain cannot cause a nested fault. */
static int readable(uint64_t va) {
    if (va < 0xffff800000000000ULL || (va & 7)) return 0;
    return vmm_virt_to_phys(va) != 0 && vmm_virt_to_phys(va + 15) != 0;
}

void backtrace_from(uint64_t rip, uint64_t rbp) {
    kprintf("backtrace (resolve with: addr2line -e kernel.elf <addr>):\n  %016lx\n", rip);
    for (int depth = 0; depth < 20 && rbp; depth++) {
        if (!readable(rbp)) { kprintf("  (frame pointer %016lx not readable)\n", rbp); break; }
        uint64_t next = ((uint64_t *)rbp)[0];
        uint64_t ret = ((uint64_t *)rbp)[1];
        if (!ret) break;
        kprintf("  %016lx\n", ret);
        if (next <= rbp) break; /* the stack grows down: callers' frames are higher */
        rbp = next;
    }
}

static void decode_error(uint64_t vec, uint64_t err) {
    if (vec == 14) {
        /* SDM 4.7, Figure 4-12 */
        kprintf("  #PF: %s, %s, %s mode%s%s%s%s  CR2=%016lx\n",
                (err & 1) ? "protection violation" : "page not present",
                (err & 2) ? "write" : "read", (err & 4) ? "user" : "supervisor",
                (err & 8) ? ", reserved bit set" : "", (err & 16) ? ", instruction fetch" : "",
                (err & 32) ? ", protection key" : "", (err & 64) ? ", shadow stack" : "",
                read_cr2());
    } else if (vec == 10 || vec == 11 || vec == 12 || vec == 13 || vec == 17) {
        if (err == 0) return;
        /* Selector error code (SDM 6.13, Figure 6-6). */
        static const char *const tbl[4] = { "GDT", "IDT", "LDT", "IDT" };
        kprintf("  error: %s index %lu%s (selector 0x%lx)\n", tbl[(err >> 1) & 3],
                (err >> 3) & 0x1FFF, (err & 1) ? ", external" : "", err & 0xFFF8);
    } else if (vec == 21) {
        kprintf("  #CP error code %lu\n", err & 0x7FFF);
    }
}

void exception_handler(struct interrupt_frame *f) {
    static int depth;
    uint64_t v = f->vector;

    if (v == 2) {
        /* NMI: on PCs typically a chipset error (SERR/IOCHK reported in port 0x61 bits 7/6)
         * or a watchdog. Report and continue rather than kill the system. */
        kprintf("cpu: NMI at rip %016lx (port61=0x%x)\n", f->rip, inb(0x61));
        return;
    }
    if (v == 1 || v == 3) {
        kprintf("cpu: %s at rip %016lx\n", exc_names[v], f->rip);
        return;
    }

    if (depth++) {
        /* Fault while reporting a fault: print as little as possible and stop. */
        kprintf("\n*** nested exception %lu at rip %016lx (err %lx)\n", v, f->rip, f->error_code);
        for (;;) { irq_disable(); cpu_halt(); }
    }

    kprintf("\n*** CPU EXCEPTION %lu: %s, error code 0x%lx\n", v, exc_names[v & 31], f->error_code);
    decode_error(v, f->error_code);
    kprintf("  RIP %016lx  CS %04lx  RFLAGS %016lx\n", f->rip, f->cs, f->rflags);
    kprintf("  RSP %016lx  SS %04lx\n", f->rsp, f->ss);
    kprintf("  RAX %016lx RBX %016lx RCX %016lx RDX %016lx\n", f->rax, f->rbx, f->rcx, f->rdx);
    kprintf("  RSI %016lx RDI %016lx RBP %016lx\n", f->rsi, f->rdi, f->rbp);
    kprintf("  R8  %016lx R9  %016lx R10 %016lx R11 %016lx\n", f->r8, f->r9, f->r10, f->r11);
    kprintf("  R12 %016lx R13 %016lx R14 %016lx R15 %016lx\n", f->r12, f->r13, f->r14, f->r15);
    kprintf("  CR0 %016lx CR2 %016lx CR3 %016lx CR4 %016lx\n", read_cr0(), read_cr2(),
            read_cr3(), read_cr4());
    backtrace_from(f->rip, f->rbp);
    panic("unhandled CPU exception %lu (%s) at %016lx", v, exc_names[v & 31], f->rip);
}
