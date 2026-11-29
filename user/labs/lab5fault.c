/* lab5fault - test the lab 5 stretch part: demand-zero paging done by YOUR
 * lab5_page_fault(). Boot with CMDLINE="pagefault=lab", then run lab5fault.
 *
 * Checks: the kernel is in pagefault=lab mode; touching N new pages calls your handler N
 * times and every page reads as zero first; data written stays; reading/writing outside a
 * region, writing read-only memory and touching PROT_NONE memory kill the child with
 * SIGSEGV; the stack can still grow; fork + copy-on-write still work; memhog-style
 * allocation of 32 MiB works. */
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include "../../kernel/include/kernel/uapi_labs.h"

static int fails;

static void check(int ok, const char *what) {
    printf("LAB5FAULT %s %s\n", ok ? "ok  " : "FAIL", what);
    fflush(stdout);
    if (!ok) fails++;
}

static void vmstat(struct k36_vmstat *s) { syscall(K36_SYS_VMSTAT, s); }

/* Run fn in a child; return the signal that killed it (0 if it exited). */
static int in_child(void (*fn)(void)) {
    pid_t p = fork();
    if (p == 0) { fn(); _exit(0); }
    int st = 0;
    waitpid(p, &st, 0);
    return WIFSIGNALED(st) ? WTERMSIG(st) : 0;
}

static volatile char *target;
static void touch_read(void) { char c = *target; (void)c; }
static void touch_write(void) { *target = 1; }

static long depth(long n) {          /* about 1 KiB of stack per call */
    volatile char pad[1000];
    pad[0] = (char)n;
    return n == 0 ? pad[0] : depth(n - 1) + pad[0];
}

int main(void) {
    struct k36_vmstat a, b;
    vmstat(&a);
    check(a.lab_mode == 1, "booted with pagefault=lab (your lab5_page_fault is in use)");
    if (a.lab_mode != 1) {
        printf("LAB5FAULT summary: not in pagefault=lab mode\n");
        return 1;
    }
    check(a.lab_calls > 0 && a.lab_ok > 0, "your handler already served this program's start-up faults");

    /* 1. demand-zero: 1024 new pages -> 1024 calls, all zero, data kept */
    const long N = 1024;
    char *m = mmap(NULL, N * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(m != MAP_FAILED, "mmap 4 MiB");
    vmstat(&a);
    long nonzero = 0;
    for (long i = 0; i < N; i++) {
        if (m[i * 4096 + 100] != 0) nonzero++;
        m[i * 4096 + 100] = (char)(i + 1);
        m[i * 4096 + 4095] = (char)(i + 2);
    }
    vmstat(&b);
    check(nonzero == 0, "every new page reads as zero");
    printf("LAB5FAULT info: %llu calls of lab5_page_fault for %ld new pages\n",
           (unsigned long long)(b.lab_calls - a.lab_calls), N);
    check(b.lab_calls - a.lab_calls >= (uint64_t)N && b.lab_calls - a.lab_calls <= (uint64_t)N + 8,
          "one fault per new page (no more: the first access maps the page for good)");
    long bad = 0;
    for (long i = 0; i < N; i++)
        if (m[i * 4096 + 100] != (char)(i + 1) || m[i * 4096 + 4095] != (char)(i + 2)) bad++;
    check(bad == 0, "data written to the new pages is still there");
    vmstat(&a);
    for (long i = 0; i < N; i++) m[i * 4096 + 7] = 1;
    vmstat(&b);
    check(b.lab_calls == a.lab_calls, "touching the pages again causes no more faults");

    /* 2. illegal accesses -> SIGSEGV */
    target = (volatile char *)0x10;
    check(in_child(touch_read) == SIGSEGV, "reading near NULL -> SIGSEGV");
    target = (volatile char *)0x0000300000000000ULL;
    check(in_child(touch_write) == SIGSEGV, "writing outside every region -> SIGSEGV");
    char *ro = mmap(NULL, 8192, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    target = ro;
    check(in_child(touch_read) == 0, "reading read-only memory works (and reads zero)");
    target = ro + 4096;
    check(in_child(touch_write) == SIGSEGV, "writing read-only memory -> SIGSEGV");
    char *none = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    target = none;
    check(in_child(touch_read) == SIGSEGV, "touching PROT_NONE memory -> SIGSEGV");
    munmap(m + 4096, 4096);
    target = m + 4096 + 10;
    check(in_child(touch_read) == SIGSEGV, "touching unmapped (munmap) memory -> SIGSEGV");

    /* 3. stack growth (done by the kernel, then your handler maps the pages) */
    check(depth(1500) == depth(1500), "the stack grows by 1.5 MiB");

    /* 4. fork + copy-on-write still work on pages your handler created */
    m[0] = 'P';
    pid_t c = fork();
    if (c == 0) { m[0] = 'C'; _exit(m[0] == 'C' ? 0 : 1); }
    int st;
    waitpid(c, &st, 0);
    check(WIFEXITED(st) && WEXITSTATUS(st) == 0 && m[0] == 'P', "fork: the child's write does not show in the parent");

    /* 5. memhog: 32 MiB of heap */
    long mib = 32, okp = 0;
    char *h = malloc((size_t)mib << 20);
    if (h) {
        for (long off = 0; off < (mib << 20); off += 4096) h[off] = (char)(off >> 12);
        for (long off = 0; off < (mib << 20); off += 4096) okp += h[off] == (char)(off >> 12);
    }
    check(h && okp == (mib << 20) / 4096, "malloc 32 MiB and touch every page (memhog)");
    free(h);

    printf("LAB5FAULT summary: %d failed\n", fails);
    return fails ? 1 : 0;
}
