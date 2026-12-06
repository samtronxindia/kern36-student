#ifndef KFS_KERNEL /* user-space test: empty in the kernel build (see wrap.sh) */
/* System call fuzzing: random system call numbers with random (mostly bad) arguments, in
 * disposable child processes. The kernel must never panic; a child may die (e.g. after
 * unmapping its own code) and is simply replaced.
 * Excluded (they would block, kill the test harness, or stop the machine): read/readv/
 * pread (block on the console), write/writev/pwrite and ioctl (garble the console),
 * poll, pause, nanosleep, clock_nanosleep, fork, vfork, exit, exit_group, kill, tkill,
 * tgkill, reboot, mount, umount2, settimeofday and clock_settime (milestone 4: the fuzzer runs
 * as root and would set the clock to garbage), clone (it creates processes and threads, like
 * fork) and futex (FUTEX_WAIT without a time-out sleeps for ever; kernel/tests/threads/
 * th_hostile.c gives both hostile arguments instead). prlimit64 is forced to pid 0 (the
 * fuzzer itself). */
#include "tlib.h"

static unsigned long rng = 88172645463325252UL;
static unsigned long rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }
static char scratch[8192] __attribute__((aligned(4096)));

static int excluded(long nr) {
    static const short ex[] = { 0, 1, 7, 16, 17, 18, 19, 20, 34, 35, 56, 57, 58, 60, 62, 164, 165, 166, 169,
                                200, 202, 227, 230, 231, 234 };
    for (unsigned i = 0; i < sizeof ex / sizeof ex[0]; i++) if (ex[i] == nr) return 1;
    return 0;
}

static long rand_arg(void) {
    switch (rnd() % 14) {
    case 0: return 0;
    case 1: return -1;
    case 2: return (long)(rnd() % 64);
    case 3: return (long)rnd();
    case 4: return (long)(0xffff800000000000UL + (rnd() % (1UL << 32)) * 8);     /* kernel HHDM */
    case 5: return (long)(0xffffffff80000000UL + (rnd() % (1UL << 24)));         /* kernel image */
    case 6: return (long)(0x0000800000000000UL + (rnd() % (1UL << 40)));         /* non-canonical */
    case 7: return (long)(0x10000000UL + (rnd() % (1UL << 30)));                 /* unmapped user */
    case 8: return (long)(0x7ffffffff000UL - (rnd() % 64));                      /* stack top edge */
    case 9: return (long)(scratch + rnd() % sizeof scratch);                     /* valid RW */
    case 10: return (long)(scratch + sizeof scratch - (rnd() % 16));             /* straddles the end */
    case 11: return 0x400000 + (long)(rnd() % 0x2000);                           /* our text (RO) */
    case 12: return (long)(rnd() & 0xffffffffUL);
    default: return (long)(-(long)(rnd() % 4096));                               /* -errno-like */
    }
}

static void fuzz_child(volatile long *count, unsigned long seed, int iters) {
    rng ^= seed * 0x9E3779B97F4A7C15UL;
    for (int i = 0; i < 8192; i++) scratch[i] = (char)rnd();
    for (int i = 0; i < iters; i++) {
        long nr;
        do {
            unsigned long r = rnd() % 100;
            nr = r < 3 ? 1000 + (long)(rnd() % 3) : (long)(rnd() % 336);
        } while (excluded(nr));
        long a[6];
        for (int k = 0; k < 6; k++) a[k] = rand_arg();
        if (nr == 302) a[0] = 0;
        if (nr == 15 && (rnd() & 7)) continue;          /* rt_sigreturn: only sometimes */
        sc6(nr, a[0], a[1], a[2], a[3], a[4], a[5]);
        __atomic_fetch_add(count, 1, __ATOMIC_SEQ_CST);
    }
    t_exit(0);
}

int main(void) {
    volatile long *count = t_mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS);
    int children = 0, died = 0;
    long t0 = now_ms();
    for (unsigned long s = 1; *count < 40000 && now_ms() - t0 < 180000; s++) {
        long pid = t_fork();
        if (pid == 0) fuzz_child(count, s, 600);
        if (pid < 0) { sleep_ms(50); continue; }
        children++;
        int st = 0;
        /* a child that blocks somewhere (e.g. wait4 on nothing) is killed after 2 s */
        long w0 = now_ms();
        while (t_wait4(pid, &st, WNOHANG) == 0) {
            if (now_ms() - w0 > 2000) { t_kill(pid, SIGKILL); t_wait4(pid, &st, 0); break; }
            sleep_ms(5);
        }
        if (!WIFEXITED(st)) died++;
    }
    tprintf("  %ld random system calls in %d child processes (%d died from their own calls) in %ld ms\n",
            *count, children, died, now_ms() - t0);
    CHECK(*count >= 40000);
    /* the system still works */
    long pid = t_fork();
    if (pid == 0) t_exit(7);
    int st;
    t_wait4(pid, &st, 0);
    CHECKEQ(WEXITSTATUS(st), 7);
    return t_failures ? 1 : 0;
}
#endif
