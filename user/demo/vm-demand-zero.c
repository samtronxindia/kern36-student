/* vm-demand-zero - memory arrives one page fault at a time
 *
 * What it shows: mmap only reserves addresses. The first touch of each page faults; the
 * kernel then takes a free physical frame, fills it with zeroes and maps it ("demand-zero").
 * Touching the same page again costs nothing. The first fault in the region also needs a
 * new page-table page.
 * OSTEP: chapter 21 ("Beyond Physical Memory: Mechanisms", the page-fault control flow)
 * and chapter 18 (pages and frames).
 * Run it under: pagewatch /usr/demo/vm-demand-zero          (one line per page)
 *               pagewatch -m /usr/demo/vm-demand-zero 64 200 (the map fills in, slowly)
 *               pagewatch -w vm-demand-zero 2      (each translation, level by level)
 * Point at: one fault per page and none for the second pass; the frame numbers (any free
 * frame, not consecutive in general); "new page-table page" before the first one; the
 * resident count growing by one per fault.
 *
 *   vm-demand-zero [PAGES [DELAY_MS]]   default 16 pages, no delay */
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <sys/mman.h>

int main(int argc, char **argv) {
    long pages = argc > 1 ? atol(argv[1]) : 16, delay = argc > 2 ? atol(argv[2]) : 0;
    if (pages < 1 || pages > 65536 || delay < 0) {
        fprintf(stderr, "usage: vm-demand-zero [PAGES [DELAY_MS]]\n");
        return 2;
    }
    char *p = mmap(NULL, (size_t)pages * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) { perror("mmap"); return 1; }
    printf("vm-demand-zero: %ld pages reserved at %p, nothing touched yet\n", pages, (void *)p);
    fflush(stdout);
    for (long i = 0; i < pages; i++) {
        p[i * 4096] = (char)(i + 1);              /* first touch: a page fault */
        if (delay) {
            struct timespec d = { delay / 1000, (delay % 1000) * 1000000L };
            nanosleep(&d, NULL);
        }
    }
    long sum = 0;
    for (long i = 0; i < pages; i++) sum += p[i * 4096] + p[i * 4096 + 100];  /* no faults now */
    printf("vm-demand-zero: touched %ld pages twice (checksum %ld); only the first touch faulted\n",
           pages, sum);
    return 0;
}
