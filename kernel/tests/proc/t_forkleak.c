#ifndef KFS_KERNEL /* user-space test: empty in the kernel build (see wrap.sh) */
/* No leaks: thousands of fork+exit (and fork+exec+exit) cycles, with children that touch
 * memory (copy-on-write copies, demand-zero pages, stack growth, mmap), must leave the free
 * physical memory exactly where it was. */
#include "tlib.h"

struct sysinfo_k { long uptime; unsigned long loads[3], totalram, freeram; char rest[80]; };
static unsigned long freeram(void) { struct sysinfo_k s; sc1(SYS_sysinfo, &s); return s.freeram; }
static volatile long data[4096];

static int cycle(int i, int do_exec) {
    long pid = t_fork();
    if (pid == 0) {
        if (do_exec) {
            char *av[] = { "t_exec", "noop", 0 };
            t_execve("/ptest/t_exec", av, 0);
            t_exit(99);
        }
        data[(i * 512) % 4096] = i;                              /* COW copy */
        volatile char *m = t_mmap(0, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS);
        m[0] = 1; m[40000] = 2;                                  /* demand-zero */
        if (i % 3 == 0) t_munmap((void *)m, 65536);
        t_brk((void *)(t_brk(0) + 8192));
        t_exit(i & 0xff);
    }
    if (pid < 0) return -1;
    int st = 0;
    if (t_wait4(pid, &st, 0) != pid) return -1;
    return do_exec ? (st == 0 ? 0 : -1) : (WEXITSTATUS(st) == (i & 0xff) ? 0 : -1);
}

int main(void) {
    for (int i = 0; i < 30; i++) cycle(i, i & 1);               /* warm up the kernel heap */
    unsigned long f0 = freeram();
    long t0 = now_ms();
    int bad = 0;
    for (int i = 0; i < 2000; i++) if (cycle(i, 0) < 0) bad++;
    unsigned long f1 = freeram();
    long t1 = now_ms();
    for (int i = 0; i < 200; i++) if (cycle(i, 1) < 0) bad++;
    unsigned long f2 = freeram();
    tprintf("  2000 fork+exit in %ld ms, 200 fork+exec+exit in %ld ms\n", t1 - t0, now_ms() - t1);
    tprintf("  free memory: before %lu, after fork/exit %lu, after fork/exec %lu (bytes)\n", f0, f1, f2);
    CHECKEQ(bad, 0);
    CHECKEQ((long)(f0 - f1), 0);
    CHECKEQ((long)(f0 - f2), 0);
    return t_failures ? 1 : 0;
}
#endif
