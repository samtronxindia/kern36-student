#ifndef KFS_KERNEL /* user-space test: empty in the kernel build (see wrap.sh) */
/* brk, mmap, munmap, mprotect, madvise: semantics, errors, faults, stack growth, OOM. */
#include "tlib.h"

static volatile long *g_addr;
static void touch_write(void *a) { (void)a; *g_addr = 1; }
static void touch_read(void *a) { (void)a; (void)*g_addr; }
static int deep(int n) { volatile char buf[1024]; buf[0] = (char)n; return n ? deep(n - 1) + buf[0] : 0; }
static void stack_2mb(void *a) { (void)a; deep(2000); t_exit(0); }

struct sysinfo_k { long uptime; unsigned long loads[3], totalram, freeram; char rest[80]; };

static void hog(void *a) {
    (void)a;
    /* Touch 3/4 of free memory, fork, and let the child write all of it: the copy-on-write
     * copies cannot all be satisfied, so the faulting child must be killed (SIGKILL), not
     * the kernel. mmap itself refuses requests larger than free memory (exit 2). */
    struct sysinfo_k si;
    sc1(SYS_sysinfo, &si);
    size_t len = (si.freeram / 4 * 3) & ~4095UL;
    volatile char *m = t_mmap(0, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS);
    if ((long)m < 0) t_exit(2);
    for (size_t i = 0; i < len; i += 4096) m[i] = 1;
    long pid = t_fork();
    if (pid == 0) { for (size_t i = 0; i < len; i += 4096) m[i] = 2; t_exit(0); }
    int st = 0;
    t_wait4(pid, &st, 0);
    t_exit(WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL ? 3 : 4);
}

int main(void) {
    /* brk */
    long b0 = t_brk(0);
    CHECK(b0 > 0x400000 && (b0 & 4095) == 0);
    CHECKEQ(t_brk((void *)(b0 + (1 << 20))), b0 + (1 << 20));
    volatile char *h = (volatile char *)b0;
    for (long i = 0; i < (1 << 20); i += 4096) { CHECK(h[i] == 0); h[i] = 1; }
    CHECKEQ(t_brk((void *)(b0 + 100)), b0 + 100);       /* shrink: pages freed */
    CHECKEQ(t_brk((void *)(b0 + 8192)), b0 + 8192);
    CHECK(h[4096] == 0);                                 /* fresh page after shrink + grow */
    CHECKEQ(t_brk((void *)(b0 + (1L << 46))), b0 + 8192);  /* huge: refused, unchanged */
    CHECKEQ(t_brk((void *)1), b0 + 8192);                 /* below the start: unchanged */

    /* mmap basics */
    volatile long *m = t_mmap(0, 3 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS);
    CHECK(m != MAP_FAILED && ((long)m & 4095) == 0);
    CHECK(m[0] == 0 && m[1000] == 0);
    m[0] = 5; m[512] = 6; m[1024] = 7;
    /* errors */
    CHECKEQ((long)t_mmap(0, 0, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS), -EINVAL);
    CHECKEQ((long)t_mmap(0, 1L << 44, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS), -ENOMEM);
    CHECKEQ((long)t_mmap(0, 4096, PROT_READ, MAP_PRIVATE), -ENODEV);     /* file mapping */
    CHECKEQ((long)t_mmap(0, 4096, 0x100, MAP_PRIVATE | MAP_ANONYMOUS), -EINVAL);
    CHECKEQ((long)t_mmap(0, 4096, PROT_READ, MAP_ANONYMOUS), -EINVAL);   /* neither shared nor private */
    CHECKEQ((long)t_mmap((void *)0xffff800000000000UL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED), -EINVAL);
    CHECKEQ((long)t_mmap((void *)0x7ffffffff000UL, 8192, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED), -EINVAL);
    CHECKEQ(t_munmap((void *)((long)m + 1), 4096), -EINVAL);
    CHECKEQ(t_mprotect((void *)0x10000000, 4096, PROT_READ), -ENOMEM);   /* unmapped */
    CHECKEQ(t_mprotect((void *)m, 4096, 0x80), -EINVAL);
    /* MAP_FIXED replaces the middle page; the others keep their data */
    void *f = t_mmap((void *)((long)m + 4096), 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED);
    CHECKEQ((long)f, (long)m + 4096);
    CHECK(m[0] == 5 && m[512] == 0 && m[1024] == 7);
    /* a hint is used when free */
    void *hint = (void *)0x200000000UL;
    CHECKEQ((long)t_mmap(hint, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS), (long)hint);

    /* munmap'ed memory faults */
    CHECKEQ(t_munmap((void *)m, 3 * 4096), 0);
    g_addr = m;
    int st = run_child(touch_read, 0);
    CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV);
    CHECKEQ(t_munmap((void *)m, 3 * 4096), 0);         /* unmapping a hole is fine */

    /* mprotect: read-only, PROT_NONE, back to RW with data preserved */
    volatile long *p = t_mmap(0, 2 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS);
    p[0] = 42; p[512] = 43;
    CHECKEQ(t_mprotect((void *)p, 4096, PROT_READ), 0);
    g_addr = p;
    st = run_child(touch_write, 0);
    CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV);
    CHECKEQ(p[0], 42);
    p[512] = 44;                                        /* the second page stayed writable */
    CHECKEQ(t_mprotect((void *)p, 2 * 4096, PROT_NONE), 0);
    st = run_child(touch_read, 0);
    CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV);
    long wr = sc3(SYS_write, 1, p, 1);                 /* the kernel cannot read it either */
    CHECK(wr == -EFAULT || wr == -ENOSYS);
    CHECKEQ(t_mprotect((void *)p, 2 * 4096, PROT_READ | PROT_WRITE), 0);
    CHECK(p[0] == 42 && p[512] == 44);

    /* madvise(DONTNEED) zeroes private anonymous memory */
    p[0] = 9;
    CHECKEQ(sc3(SYS_madvise, p, 4096, 4), 0);
    CHECKEQ(p[0], 0);
    CHECKEQ(sc3(SYS_madvise, (long)p + 1, 4096, 4), -EINVAL);

    /* demand-zero: a large mapping costs nothing until touched */
    struct sysinfo_k si;
    sc1(SYS_sysinfo, &si);
    unsigned long free0 = si.freeram;
    volatile char *big = t_mmap(0, 64 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS);
    CHECK(big != MAP_FAILED);
    sc1(SYS_sysinfo, &si);
    CHECK(free0 - si.freeram < (1 << 20));
    for (long i = 0; i < (64 << 20); i += 16 * 4096) CHECK(big[i] == 0);
    CHECKEQ(t_munmap((void *)big, 64 << 20), 0);

    /* the stack grows on demand (2 MiB of recursion) */
    st = run_child(stack_2mb, 0);
    CHECKEQ(st, 0);

    /* memory exhaustion: only on small machines (touching 4 GiB is slow under TCG) */
    sc1(SYS_sysinfo, &si);
    if (si.totalram <= (600UL << 20)) {
        st = run_child(hog, 0);
        tprintf("  memory hog ended with status %x\n", st);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 3);
        CHECKEQ((long)t_mmap(0, si.freeram + (64 << 20), PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS), -ENOMEM);
        sc1(SYS_sysinfo, &si);
        CHECK(si.freeram > free0 - (8 << 20));
    }
    return t_failures ? 1 : 0;
}
#endif
