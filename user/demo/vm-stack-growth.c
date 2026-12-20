/* vm-stack-growth - the stack grows down, one page fault at a time
 *
 * What it shows: exec gives a program a 128 KiB stack region; only its top pages are
 * present. A deep recursion (4 KiB of local variables per call) touches one new page per
 * call: inside the region each is a demand-zero fault; below it the kernel first EXTENDS
 * the region ("the stack grew down to ...", up to the 8 MiB limit, RLIMIT_STACK) and then
 * maps a zeroed page.
 * OSTEP: chapter 13 (the address space: code, heap, stack) and chapter 21 (page faults).
 * Run it under: pagewatch /usr/demo/vm-stack-growth       pagewatch -m /usr/demo/vm-stack-growth 64
 * Point at: the addresses going DOWN by 0x1000 per fault, the region name "stack", and
 * the change from plain demand-zero faults to "the stack grew down to" once the recursion
 * passes the first 128 KiB.
 *
 *   vm-stack-growth [DEPTH]   default 48 calls (about 192 KiB of stack) */
#include <stdio.h>
#include <stdlib.h>

static long down(long n) {
    volatile char frame[4000];              /* about one page of stack per call */
    frame[0] = (char)n;
    frame[3999] = (char)n;
    if (n <= 1) return frame[0];
    return down(n - 1) + frame[3999];
}

int main(int argc, char **argv) {
    long depth = argc > 1 ? atol(argv[1]) : 48;
    if (depth < 1 || depth > 1900) { fprintf(stderr, "usage: vm-stack-growth [DEPTH (1-1900)]\n"); return 2; }
    int here;
    printf("vm-stack-growth: main's frame is near %p; recursing %ld calls of ~4 KiB\n", (void *)&here, depth);
    fflush(stdout);
    long r = down(depth);
    printf("vm-stack-growth: done (%ld); the stack reached about %p\n", r,
           (void *)((char *)&here - depth * 4096));
    return 0;
}
