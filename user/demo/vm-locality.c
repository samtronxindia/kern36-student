/* vm-locality - row-major vs column-major: same pages, other order
 *
 * What it shows: a 2-D array of ROWS x 1024 ints (one 4 KiB page per row) is summed twice,
 * each time in a FRESH array (so every page faults once): row by row, and column by
 * column. Both make exactly one page fault per page: kern36 never takes a page away
 * again (no swapping), so the order cannot change how many. What changes is WHEN they
 * happen (row-major: one fault, then 1024 accesses to that page; column-major: all the
 * faults in the first pass down the first column, then every access jumps to another
 * page) and the time, because each access to a different page needs a different TLB entry
 * and cache line. On a system with page replacement and too little memory, the
 * column-major order would also fault again and again (OSTEP 22, thrashing).
 * OSTEP: chapter 19 (TLBs, "locality"), chapter 22 (replacement policy and locality).
 * Run it under: plain (the times)   or   pagewatch /usr/demo/vm-locality 32 (fault order)
 * Point at: equal fault counts, the faults bunched at the start for column-major, the
 * time ratio.
 *
 *   vm-locality [ROWS]   default 512 rows (2 MiB per array) */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include "../../kernel/include/kernel/uapi_labs.h"   /* k36_vmstat: page-fault counters */

#define COLS 1024

static long faults(void) {
    struct k36_vmstat s;
    if (syscall(K36_SYS_VMSTAT, &s) < 0) return -1;   /* not on kern36 */
    return (long)s.faults;
}

static long ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000L + t.tv_nsec;
}

static int *fresh(long rows) {
    int *a = mmap(NULL, (size_t)rows * COLS * sizeof(int), PROT_READ | PROT_WRITE,
                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (a == MAP_FAILED) { perror("mmap"); exit(1); }
    return a;
}

int main(int argc, char **argv) {
    long rows = argc > 1 ? atol(argv[1]) : 512;
    if (rows < 1 || rows > 16384) { fprintf(stderr, "usage: vm-locality [ROWS]\n"); return 2; }
    volatile long sum = 0;
    for (int pass = 0; pass < 2; pass++) {
        int *a = fresh(rows);
        long f0 = faults(), t0 = ns();
        if (pass == 0) {
            for (long r = 0; r < rows; r++)
                for (long c = 0; c < COLS; c++) sum += a[r * COLS + c]++;
        } else {
            for (long c = 0; c < COLS; c++)
                for (long r = 0; r < rows; r++) sum += a[r * COLS + c]++;
        }
        long t1 = ns(), f1 = faults();
        printf("vm-locality: %-12s %ld pages: %ld page faults, %ld ms\n", pass ? "column-major" : "row-major",
               rows, f0 < 0 ? -1 : f1 - f0, (t1 - t0) / 1000000);
        fflush(stdout);
        munmap(a, (size_t)rows * COLS * sizeof(int));
    }
    return 0;
}
