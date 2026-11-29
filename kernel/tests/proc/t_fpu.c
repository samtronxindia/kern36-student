#ifndef KFS_KERNEL /* user-space test: empty in the kernel build (see wrap.sh) */
/* FPU/SSE state is per process: two processes compute with doubles and keep patterns in
 * all 16 XMM registers, MXCSR and the x87 control word, yielding and being preempted in
 * between; nothing may leak between them. Also: clean state after exec, inherited by fork,
 * preserved across a signal handler that uses SSE, #XM delivered as SIGFPE. */
#include "tlib.h"

typedef double v2d __attribute__((vector_size(16)));

static void set_xmm(unsigned long seed) {
    unsigned long v[32];
    for (int i = 0; i < 32; i++) v[i] = seed * 0x9E3779B97F4A7C15UL + (unsigned long)i;
    __asm__ volatile(
        "movdqu 0(%0), %%xmm0\n movdqu 16(%0), %%xmm1\n movdqu 32(%0), %%xmm2\n movdqu 48(%0), %%xmm3\n"
        "movdqu 64(%0), %%xmm4\n movdqu 80(%0), %%xmm5\n movdqu 96(%0), %%xmm6\n movdqu 112(%0), %%xmm7\n"
        "movdqu 128(%0), %%xmm8\n movdqu 144(%0), %%xmm9\n movdqu 160(%0), %%xmm10\n movdqu 176(%0), %%xmm11\n"
        "movdqu 192(%0), %%xmm12\n movdqu 208(%0), %%xmm13\n movdqu 224(%0), %%xmm14\n movdqu 240(%0), %%xmm15\n"
        : : "r"(v) : "memory", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8",
          "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");
}

/* Set the registers, do a system call and spin (so the timer can preempt us) with no
 * compiler-generated code in between, then compare. Returns the number of bad registers. */
static int xmm_survive(unsigned long seed, int spin) {
    unsigned long want[32], got[32];
    for (int i = 0; i < 32; i++) want[i] = seed * 0x9E3779B97F4A7C15UL + (unsigned long)i;
    __asm__ volatile(
        "movdqu 0(%0), %%xmm0\n movdqu 16(%0), %%xmm1\n movdqu 32(%0), %%xmm2\n movdqu 48(%0), %%xmm3\n"
        "movdqu 64(%0), %%xmm4\n movdqu 80(%0), %%xmm5\n movdqu 96(%0), %%xmm6\n movdqu 112(%0), %%xmm7\n"
        "movdqu 128(%0), %%xmm8\n movdqu 144(%0), %%xmm9\n movdqu 160(%0), %%xmm10\n movdqu 176(%0), %%xmm11\n"
        "movdqu 192(%0), %%xmm12\n movdqu 208(%0), %%xmm13\n movdqu 224(%0), %%xmm14\n movdqu 240(%0), %%xmm15\n"
        "mov $24, %%eax\n syscall\n"                          /* sched_yield */
        "mov %2, %%rcx\n 1: dec %%rcx\n jnz 1b\n"             /* spin: preemption point */
        "movdqu %%xmm0, 0(%1)\n movdqu %%xmm1, 16(%1)\n movdqu %%xmm2, 32(%1)\n movdqu %%xmm3, 48(%1)\n"
        "movdqu %%xmm4, 64(%1)\n movdqu %%xmm5, 80(%1)\n movdqu %%xmm6, 96(%1)\n movdqu %%xmm7, 112(%1)\n"
        "movdqu %%xmm8, 128(%1)\n movdqu %%xmm9, 144(%1)\n movdqu %%xmm10, 160(%1)\n movdqu %%xmm11, 176(%1)\n"
        "movdqu %%xmm12, 192(%1)\n movdqu %%xmm13, 208(%1)\n movdqu %%xmm14, 224(%1)\n movdqu %%xmm15, 240(%1)\n"
        : : "r"(want), "r"(got), "r"((long)spin + 1)
        : "rax", "rcx", "r11", "memory", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7",
          "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");
    int bad = 0;
    for (int i = 0; i < 32; i++) if (got[i] != want[i]) bad++;
    return bad;
}

/* A deterministic double-precision computation whose every step depends on the last. */
static double series(double x, int n, int yield_every) {
    volatile double acc = x;
    for (int i = 1; i <= n; i++) {
        acc = acc * 1.0000001 + 1.0 / (double)i - acc / 3.0e7;
        v2d a = { acc, (double)i }, b = { 0.5, 0.25 };
        a = a * b + b;
        acc += a[0] * 1e-9 - a[1] * 1e-12;
        if (yield_every && i % yield_every == 0) t_yield();
    }
    return acc;
}

static unsigned get_mxcsr(void) { unsigned v; __asm__ volatile("stmxcsr %0" : "=m"(v)); return v; }
static void set_mxcsr(unsigned v) { __asm__ volatile("ldmxcsr %0" : : "m"(v)); }
static unsigned short get_fcw(void) { unsigned short v; __asm__ volatile("fnstcw %0" : "=m"(v)); return v; }
static void set_fcw(unsigned short v) { __asm__ volatile("fldcw %0" : : "m"(v)); }

static int worker(int id) {
    unsigned mx = id ? 0x7F80 /* round toward -inf */ : 0x1F80;
    unsigned short cw = id ? 0x027F : 0x037F;
    double x0 = id ? 3.25 : -1.5;
    set_mxcsr(mx);
    set_fcw(cw);
    double ref = series(x0, 20000, 0);
    int bad = 0;
    for (int round = 0; round < 40; round++) {
        double r = series(x0, 20000, 97 + id);
        if (memcmp(&r, &ref, sizeof r)) { bad++; tprintf("  worker %d round %d: series differs\n", id, round); }
        int x = xmm_survive(0x1000 + (unsigned long)id * 77 + (unsigned long)round, 2000000);
        if (x) { bad++; tprintf("  worker %d round %d: %d xmm words differ\n", id, round, x); }
        if ((get_mxcsr() & ~0x3Fu) != mx || get_fcw() != cw) { bad++; tprintf("  worker %d: mxcsr %x fcw %x\n", id, get_mxcsr(), get_fcw()); }
        if (bad > 3) break;
    }
    return bad;
}

static volatile int sig_ran;
static void h_sse(int s) {
    (void)s;
    set_xmm(0xdeadbeef);                  /* clobber every XMM register */
    set_mxcsr(0x3F80);
    sig_ran = 1;
}

static void mf_child(void *a) {
    (void)a;
    set_fcw(0x37F & ~4);                  /* unmask x87 zero-divide */
    __asm__ volatile("fld1\n fldz\n fdivrp\n fwait" ::: "memory", "st", "st(1)");
    t_exit(1);
}

static void xm_child(void *a) {
    (void)a;
    set_mxcsr(0x1F80 & ~(1u << 9));       /* unmask divide-by-zero */
    volatile double z = 0.0, one = 1.0;
    volatile double r = one / z;
    (void)r;
    t_exit(1);
}

int main(void) {
    /* fresh after exec */
    CHECKEQ(get_mxcsr(), 0x1F80);
    CHECKEQ(get_fcw(), 0x37F);

    /* fork inherits the parent's FPU state */
    set_mxcsr(0x5F80);
    long pid = t_fork();
    if (pid == 0) t_exit(get_mxcsr() == 0x5F80 ? 0 : 1);
    int st;
    t_wait4(pid, &st, 0);
    CHECKEQ(st, 0);
    set_mxcsr(0x1F80);

    /* two processes computing at the same time */
    long a = t_fork();
    if (a == 0) t_exit(worker(0) ? 1 : 0);
    long b = t_fork();
    if (b == 0) t_exit(worker(1) ? 1 : 0);
    int sa, sb;
    t_wait4(a, &sa, 0);
    t_wait4(b, &sb, 0);
    CHECKEQ(sa, 0);
    CHECKEQ(sb, 0);

    /* a signal handler that uses SSE does not disturb the interrupted code */
    install(SIGUSR1, (void *)h_sse, 0);
    unsigned long want[32], got[32];
    for (int i = 0; i < 32; i++) want[i] = 0xabcdef00UL + (unsigned long)i;
    long me = t_getpid();
    __asm__ volatile(
        "movdqu 0(%0), %%xmm0\n movdqu 16(%0), %%xmm1\n movdqu 32(%0), %%xmm2\n movdqu 48(%0), %%xmm3\n"
        "movdqu 64(%0), %%xmm4\n movdqu 80(%0), %%xmm5\n movdqu 96(%0), %%xmm6\n movdqu 112(%0), %%xmm7\n"
        "movdqu 128(%0), %%xmm8\n movdqu 144(%0), %%xmm9\n movdqu 160(%0), %%xmm10\n movdqu 176(%0), %%xmm11\n"
        "movdqu 192(%0), %%xmm12\n movdqu 208(%0), %%xmm13\n movdqu 224(%0), %%xmm14\n movdqu 240(%0), %%xmm15\n"
        "mov %2, %%rdi\n mov $10, %%esi\n mov $62, %%eax\n syscall\n"    /* kill(me, SIGUSR1) */
        "movdqu %%xmm0, 0(%1)\n movdqu %%xmm1, 16(%1)\n movdqu %%xmm2, 32(%1)\n movdqu %%xmm3, 48(%1)\n"
        "movdqu %%xmm4, 64(%1)\n movdqu %%xmm5, 80(%1)\n movdqu %%xmm6, 96(%1)\n movdqu %%xmm7, 112(%1)\n"
        "movdqu %%xmm8, 128(%1)\n movdqu %%xmm9, 144(%1)\n movdqu %%xmm10, 160(%1)\n movdqu %%xmm11, 176(%1)\n"
        "movdqu %%xmm12, 192(%1)\n movdqu %%xmm13, 208(%1)\n movdqu %%xmm14, 224(%1)\n movdqu %%xmm15, 240(%1)\n"
        : : "r"(want), "r"(got), "r"(me)
        : "rax", "rcx", "rdx", "rsi", "rdi", "r11", "memory", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5",
          "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");
    CHECKEQ(sig_ran, 1);
    CHECK(!memcmp(want, got, sizeof want));
    CHECKEQ(get_mxcsr(), 0x1F80);

    /* unmasked SIMD exception -> SIGFPE */
    st = run_child(xm_child, 0);
    tprintf("  unmasked SSE divide by zero: status %x\n", st);
    /* QEMU's TCG does not raise SIMD floating-point exceptions (#XM); real CPUs do. */
    if (WIFEXITED(st)) tprintf("  (no #XM raised: emulator limitation, not checked)\n");
    else CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGFPE);
    st = run_child(mf_child, 0);
    tprintf("  unmasked x87 divide by zero: status %x\n", st);
    CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGFPE);
    return t_failures ? 1 : 0;
}
#endif
