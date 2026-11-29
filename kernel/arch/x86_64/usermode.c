/* User-mode support on x86_64: the SYSCALL MSRs, FPU/SSE state, the C side of system call
 * entry and of the return to user mode, FS/GS base, machine reset/power-off, randomness.
 * The assembly half is uentry.S. */
#include <kernel/acpi.h>
#include <kernel/core.h>
#include <kernel/io.h>
#include <kernel/kerrno.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/proc_internal.h>
#include <kernel/string.h>
#include <kernel/syscall.h>
#include <kernel/timer.h>
#include <kernel/trace.h>
#include <kernel/uaccess.h>
#include <kernel/vfs.h>

/* Temporary test-only system call 1999 "debug_puts(const char *s)" so that test programs
 * can print before the I/O subsystem's write(2) exists. Not in the system call table.
 * Remove this define (and the tests fall back to write(1)) once write works everywhere. */
#define PROC_DEBUG_SYSCALL 1

#define MSR_EFER   0xC0000080
#define MSR_STAR   0xC0000081
#define MSR_LSTAR  0xC0000082
#define MSR_FMASK  0xC0000084
#define MSR_FS_BASE 0xC0000100
#define MSR_GS_BASE 0xC0000101
#define EFER_SCE   (1ULL << 0)

#define RFLAGS_IF  0x200ULL
/* Flags user code may change (Linux FIX_EFLAGS + ID): CF PF AF ZF SF TF DF OF AC ID. */
#define RFLAGS_USER_MASK (0x40DD5ULL | 0x200000ULL)

extern char syscall_entry[];

/* ---- FPU / SSE (Intel SDM Vol. 3A 13.1, Vol. 1 10.5 FXSAVE) ---------------------- */

static uint8_t fpu_clean[512] __attribute__((aligned(16)));
static uint32_t mxcsr_mask = 0xFFBF;

void fpu_save(void *area)          { __asm__ volatile("fxsave64 (%0)" : : "r"(area) : "memory"); }
void fpu_restore(const void *area) { __asm__ volatile("fxrstor64 (%0)" : : "r"(area) : "memory"); }
void fpu_init_state(void *area)    { memcpy(area, fpu_clean, 512); }
uint32_t fpu_mxcsr_mask(void)      { return mxcsr_mask; }

static void fpu_init(void) {
    /* CR0: EM=0 (no x87 emulation), MP=1 (WAIT honours TS), NE=1 (native #MF reporting),
     * TS=0 (eager switching: we never use the lazy #NM trick). CR4: OSFXSR=1 (FXSAVE/SSE
     * enabled), OSXMMEXCPT=1 (unmasked SIMD exceptions raise #XM, not #UD). OSXSAVE stays
     * off, so CPUID does not advertise AVX to user space and FXSAVE covers all state. */
    uint64_t cr0;
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    cr0 &= ~((1ULL << 2) | (1ULL << 3));
    cr0 |= (1ULL << 1) | (1ULL << 5);
    __asm__ volatile("mov %0, %%cr0" : : "r"(cr0) : "memory");
    write_cr4(read_cr4() | (1ULL << 9) | (1ULL << 10));

    static uint8_t probe[512] __attribute__((aligned(16)));
    __asm__ volatile("fninit");
    fpu_save(probe);
    uint32_t m;
    memcpy(&m, probe + 28, 4);          /* MXCSR_MASK; 0 means the default 0xFFBF */
    if (m) mxcsr_mask = m;

    /* The state every new program starts with: FCW 0x37F (FNINIT), all x87 tags empty,
     * MXCSR 0x1F80 (all SIMD exceptions masked, round to nearest), registers zero. */
    memset(fpu_clean, 0, sizeof fpu_clean);
    fpu_clean[0] = 0x7F; fpu_clean[1] = 0x03;
    uint32_t mx = 0x1F80;
    memcpy(fpu_clean + 24, &mx, 4);
    fpu_restore(fpu_clean);
}

void arch_set_fs_base(uint64_t v) { wrmsr(MSR_FS_BASE, v); }
void arch_set_gs_base(uint64_t v) { wrmsr(MSR_GS_BASE, v); }

void arch_user_init(void) {
    fpu_init();
    /* SYSCALL: CS = STAR[47:32] (kernel code 0x08), SS = that + 8 (0x10). STAR[63:48] is
     * for SYSRET (unused): user SS = +8 = 0x1b, user CS = +16 = 0x23. FMASK clears IF, DF,
     * TF, AC and NT on entry so the stub runs with interrupts off until it is on the
     * kernel stack. */
    wrmsr(MSR_EFER, rdmsr(MSR_EFER) | EFER_SCE);
    wrmsr(MSR_STAR, ((uint64_t)GDT_KERNEL_DS << 48) | ((uint64_t)GDT_KERNEL_CS << 32));
    wrmsr(MSR_LSTAR, (uint64_t)syscall_entry);
    wrmsr(MSR_FMASK, RFLAGS_IF | 0x400 | 0x100 | 0x40000 | 0x4000);
    kprintf("proc: syscall via LSTAR=%p, SSE enabled (MXCSR mask %x), random source %s\n",
            (void *)syscall_entry, mxcsr_mask, random_source());
}

/* ---- system call entry / return to user ------------------------------------------- */

#ifdef PROC_DEBUG_SYSCALL
static long debug_puts(long uptr) {
    char buf[256];
    long n = strncpy_from_user(buf, (const char *)uptr, sizeof buf);
    if (n == -ENAMETOOLONG) { buf[sizeof buf - 1] = 0; n = sizeof buf - 1; }
    if (n < 0) return n;
    kputs(buf);
    return n;
}
#endif

static inline long do_syscall(struct interrupt_frame *f) {
    long nr = (long)f->rax;
#ifdef PROC_DEBUG_SYSCALL
    if (nr == 1999) return debug_puts((long)f->rdi);
#endif
    return syscall_dispatch(nr, (long)f->rdi, (long)f->rsi, (long)f->rdx, (long)f->r10,
                            (long)f->r8, (long)f->r9);
}

#ifdef PROC_DEBUG_SYSCALL
#define IS_DEBUG_CALL(nr) ((nr) == 1999)
#else
#define IS_DEBUG_CALL(nr) 0
#endif

/* The rare cases, out of line and marked cold so that the common path keeps its short
 * prologue: tracing is on (record the entry and the result, kernel/trace/trace.c), or
 * the test-only call 1999. */
static __attribute__((noinline, cold)) long slow_syscall(struct interrupt_frame *f) {
    if (!trace_on) return do_syscall(f);
    struct trace_sys_state st;
    int traced = trace_sys_enter(f, &st);
    long r = do_syscall(f);
    if (traced) trace_sys_exit(&st, r);
    return r;
}

/* Called by syscall_entry with the frame at the top of the kernel stack and IF=0. The
 * system call runs with interrupts enabled; the value for RAX goes back into the frame.
 *
 * This is the moment the CPU has just switched from ring 3 to ring 0: the `syscall`
 * instruction loaded the kernel's CS (CPL 0) from the STAR MSR and jumped to LSTAR.
 * Tracing costs the common path one load of trace_on and one OR: it shares its single
 * branch with the existing test for call 1999 (docs/tracing.md, section 7). */
void syscall_c(struct interrupt_frame *f) {
    irq_enable();
    long nr = (long)f->rax;
    long r;
    if (__builtin_expect(trace_on | IS_DEBUG_CALL(nr), 0)) r = slow_syscall(f);
    else r = syscall_dispatch(nr, (long)f->rdi, (long)f->rsi, (long)f->rdx, (long)f->r10,
                              (long)f->r8, (long)f->r9);
    f->rax = (uint64_t)r;
    irq_disable();
}

/* Last stop before IRETQ to user mode (IF=0): give up the CPU if the time slice is over,
 * deliver pending signals, and make sure the frame can only return to ring 3 with sane
 * flags whatever a system call (execve, rt_sigreturn) wrote into it. */
void user_return_work(struct interrupt_frame *f) {
    for (;;) {
        if (need_resched) { sched_preempt(); continue; }
        int r = signal_deliver(f);
        if (r == 1) continue;
        break;                          /* nothing pending, or a handler frame was built */
    }
    f->cs = GDT_USER_CS | 3;
    f->ss = GDT_USER_DS | 3;
    f->rflags = (f->rflags & RFLAGS_USER_MASK) | RFLAGS_IF | 0x2;
}

/* ---- reset / power off (process context, filesystems already synced) ----------------- */

void machine_halt(void) {
    kprintf("proc: system halted\n");
    irq_disable();
    for (;;) cpu_halt();
}

void machine_restart(void) {
    kprintf("proc: restarting\n");
    acpi_reset();                       /* FADT reset register via ACPICA; returns if unusable */
    irq_disable();
    outb(0xCF9, 0x02); io_wait();
    outb(0xCF9, 0x06);                  /* chipset reset control register (Intel PCH, QEMU) */
    timer_udelay(50000);
    for (int i = 0; i < 100000 && (inb(0x64) & 0x02); i++) ;
    outb(0x64, 0xFE);                   /* fallback: pulse CPU reset through the i8042 */
    timer_udelay(50000);
    struct { uint16_t limit; uint64_t base; } __attribute__((packed)) null_idt = { 0, 0 };
    __asm__ volatile("lidt %0; int3" : : "m"(null_idt)); /* last resort: triple fault */
    for (;;) cpu_halt();
}

/* ACPI S5 soft-off (ACPI 6.x 7.4.2 / 16.1.7): SLP_TYPa comes from the \_S5 package in the
 * DSDT. Without an AML interpreter we use the well-known byte pattern
 * NameOp "_S5_" PackageOp PkgLength NumElements {BytePrefix? value}..., which is what
 * every firmware we have seen (QEMU, OVMF, typical laptops) emits. */
static int s5_slp_typ(uint8_t *typa, uint8_t *typb) {
    const struct acpi_sdt_header *d = acpi_find_table("DSDT", 0);
    if (!d) return -1;
    const uint8_t *p = (const uint8_t *)d, *end = p + d->length;
    for (const uint8_t *q = p + sizeof *d; q + 8 < end; q++) {
        if (memcmp(q, "_S5_", 4) || q[4] != 0x12) continue;
        q += 5;
        q += ((*q >> 6) & 3) + 1;       /* PkgLength */
        q++;                            /* NumElements */
        uint8_t v[2];
        for (int i = 0; i < 2 && q < end; i++) {
            if (*q == 0x0A) q++;        /* BytePrefix */
            v[i] = *q == 0x01 ? 1 : (*q == 0x00 ? 0 : *q);
            q++;
        }
        *typa = v[0]; *typb = v[1];
        return 0;
    }
    return -1;
}

void machine_power_off(void) {
    kprintf("proc: powering off\n");
    acpi_power_off();                   /* ACPICA S5 (_PTS, \\_S5); returns only if unusable */
    const uint8_t *fadt = (const uint8_t *)acpi_find_table("FACP", 0);
    uint8_t ta = 0, tb = 0;
    if (fadt && s5_slp_typ(&ta, &tb) == 0) {
        uint32_t pm1a, pm1b, smi; uint8_t en;
        memcpy(&smi, fadt + 48, 4); en = fadt[52];
        memcpy(&pm1a, fadt + 64, 4); memcpy(&pm1b, fadt + 68, 4);
        if (pm1a) {
            if (smi && en && !(inw((uint16_t)pm1a) & 1)) {   /* SCI_EN clear: enable ACPI */
                outb((uint16_t)smi, en);
                for (int i = 0; i < 300 && !(inw((uint16_t)pm1a) & 1); i++) timer_udelay(1000);
            }
            irq_disable();
            outw((uint16_t)pm1a, (uint16_t)((ta << 10) | (1 << 13)));
            if (pm1b) outw((uint16_t)pm1b, (uint16_t)((tb << 10) | (1 << 13)));
            timer_udelay(100000);
        }
    }
    kprintf("proc: ACPI power off did not work\n");
    machine_halt();
}

/* ---- randomness --------------------------------------------------------------------- */

static int have_rdrand = -1;
static uint64_t prng_state;

const char *random_source(void) {
    if (have_rdrand < 0) {
        uint32_t a, b, c, d;
        cpuid(1, 0, &a, &b, &c, &d);
        have_rdrand = (c >> 30) & 1;
    }
    return have_rdrand ? "RDRAND" : "splitmix64 PRNG seeded from TSC + RTC (not cryptographic)";
}

uint64_t random_u64(void) {
    random_source();
    if (have_rdrand) {
        for (int i = 0; i < 10; i++) {      /* Intel DRNG guide: retry up to 10 times */
            uint64_t v; uint8_t ok;
            __asm__ volatile("rdrand %0; setc %1" : "=r"(v), "=qm"(ok));
            if (ok) return v;
        }
    }
    uint64_t f = irq_save();
    if (!prng_state) prng_state = rdtsc() ^ (vfs_now_ns() * 0x9E3779B97F4A7C15ULL);
    prng_state += 0x9E3779B97F4A7C15ULL ^ (rdtsc() << 17);  /* stir in timing jitter */
    uint64_t z = prng_state;
    irq_restore(f);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}
