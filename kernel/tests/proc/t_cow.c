#ifndef KFS_KERNEL /* user-space test: empty in the kernel build (see wrap.sh) */
/* Copy-on-write isolation after fork, in both directions, for data, bss, heap, stack and
 * private mmap; MAP_SHARED|MAP_ANONYMOUS really is shared; fork does not copy eagerly. */
#include "tlib.h"

static volatile long data_var = 1234;
static volatile long bss_arr[2048];               /* 16 KiB: several pages */

struct sysinfo_k { long uptime; unsigned long loads[3], totalram, freeram; char rest[80]; };
static unsigned long freeram(void) { struct sysinfo_k s; sc1(SYS_sysinfo, &s); return s.freeram; }

int main(void) {
    volatile long stack_var = 77;
    long brk0 = t_brk(0);
    volatile long *heap = (volatile long *)brk0;
    CHECKEQ(t_brk((void *)(brk0 + 65536)), brk0 + 65536);
    for (int i = 0; i < 8192; i++) heap[i] = i;
    for (int i = 0; i < 2048; i++) bss_arr[i] = i * 3;
    size_t mlen = 1 << 20;
    volatile long *priv = t_mmap(0, mlen, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS);
    for (size_t i = 0; i < mlen / 8; i += 512) priv[i] = (long)i;
    volatile long *shared = t_mmap(0, 8192, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS);
    CHECK(priv != MAP_FAILED && shared != MAP_FAILED);
    shared[0] = 1;

    /* child writes everything; parent must not see it */
    long pid = t_fork();
    if (pid == 0) {
        data_var = -1; stack_var = -1;
        for (int i = 0; i < 8192; i++) heap[i] = -i;
        for (int i = 0; i < 2048; i++) bss_arr[i] = -1;
        for (size_t i = 0; i < mlen / 8; i += 512) priv[i] = -1;
        int ok = data_var == -1 && stack_var == -1 && heap[100] == -100 && bss_arr[5] == -1 && priv[512] == -1;
        shared[0] = 2;
        shared[1000] = 0x5151;
        t_exit(ok ? 0 : 1);
    }
    int st;
    t_wait4(pid, &st, 0);
    CHECKEQ(st, 0);
    CHECKEQ(data_var, 1234);
    CHECKEQ(stack_var, 77);
    int heap_ok = 1, bss_ok = 1, priv_ok = 1;
    for (int i = 0; i < 8192; i++) if (heap[i] != i) heap_ok = 0;
    for (int i = 0; i < 2048; i++) if (bss_arr[i] != i * 3) bss_ok = 0;
    for (size_t i = 0; i < mlen / 8; i += 512) if (priv[i] != (long)i) priv_ok = 0;
    CHECK(heap_ok); CHECK(bss_ok); CHECK(priv_ok);
    CHECKEQ(shared[0], 2);                       /* shared mapping: the child's write is visible */
    CHECKEQ(shared[1000], 0x5151);

    /* parent writes while the child still holds the old copy */
    pid = t_fork();
    if (pid == 0) {
        while (shared[0] != 3) t_yield();
        int ok = data_var == 1234 && heap[10] == 10 && bss_arr[7] == 21 && priv[512] == 512 && stack_var == 77;
        t_exit(ok ? 0 : 1);
    }
    data_var = 5; heap[10] = 0; bss_arr[7] = 0; priv[512] = 0; stack_var = 0;
    shared[0] = 3;
    t_wait4(pid, &st, 0);
    CHECKEQ(st, 0);

    /* fork does not copy memory eagerly: a 16 MiB touched mapping costs (almost) nothing */
    size_t blen = 16 << 20;
    volatile char *big = t_mmap(0, blen, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS);
    for (size_t i = 0; i < blen; i += 4096) big[i] = 1;
    unsigned long before = freeram();
    pid = t_fork();
    if (pid == 0) {
        volatile unsigned long *sh = (volatile unsigned long *)shared;
        sh[2] = freeram();
        for (size_t i = 0; i < blen / 2; i += 4096) big[i] = 2;   /* now copy half */
        sh[3] = freeram();
        t_exit(big[0] == 2 ? 0 : 1);
    }
    t_wait4(pid, &st, 0);
    CHECKEQ(st, 0);
    unsigned long at_fork = ((volatile unsigned long *)shared)[2], after_copy = ((volatile unsigned long *)shared)[3];
    tprintf("  free before fork %lu KiB, in child %lu KiB, after writing 8 MiB %lu KiB\n",
            before >> 10, at_fork >> 10, after_copy >> 10);
    CHECK(before - at_fork < (2u << 20));       /* page tables + kernel stack only */
    CHECK(at_fork - after_copy >= (8u << 20));  /* each written page was copied */
    CHECK(big[0] == 1);
    CHECKEQ(freeram(), before);                 /* all of the child's pages came back */
    return t_failures ? 1 : 0;
}
#endif
