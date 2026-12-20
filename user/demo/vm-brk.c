/* vm-brk - the heap grows: brk moves, pages arrive on touch
 *
 * What it shows: malloc gets memory from the kernel by moving the "program break" (brk):
 * the heap region grows, but no page is present until it is touched. Allocating 40 blocks
 * of 8 KiB and writing to each makes malloc grow the heap a few times (64 KiB or more at
 * a time) and every page of it fault in, one by one.
 * OSTEP: chapter 14 (brk/sbrk, "the memory API") and chapter 17 (where malloc's memory
 * comes from); chapter 21 for the faults.
 * Run it under: pagewatch /usr/demo/vm-brk            pagewatch -m /usr/demo/vm-brk
 *               mallocwatch /usr/demo/vm-brk 4         (the same from the allocator's side)
 * Point at: "brk: heap end A -> B (+64 KiB): new pages not present yet", then the heap
 * faults filling exactly that range; the heap region of the map growing.
 *
 *   vm-brk [BLOCKS]   default 40 blocks of 8 KiB */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv) {
    long n = argc > 1 ? atol(argv[1]) : 40;
    if (n < 1 || n > 10000) { fprintf(stderr, "usage: vm-brk [BLOCKS]\n"); return 2; }
    void *start = sbrk(0);
    printf("vm-brk: the heap ends at %p before any malloc\n", start);
    fflush(stdout);
    char **b = malloc((size_t)n * sizeof *b);
    if (!b) return 1;
    for (long i = 0; i < n; i++) {
        b[i] = malloc(8192);
        if (!b[i]) { perror("malloc"); return 1; }
        memset(b[i], (int)i, 8192);              /* touch both pages */
    }
    printf("vm-brk: %ld blocks of 8 KiB; the heap now ends at %p (%ld KiB more)\n", n, sbrk(0),
           (long)((char *)sbrk(0) - (char *)start) / 1024);
    return 0;
}
