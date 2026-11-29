/* tr_fault: page faults and a context switch for the ktrace test. Maps 4 fresh anonymous
 * pages (nothing is behind them yet), writes to each (4 not-present page faults, which
 * the kernel fixes by allocating a zeroed page: demand paging), then sleeps 20 ms (the
 * scheduler switches to another process or idle). */
#include <stdio.h>
#include <sys/mman.h>
#include <time.h>

int main(void) {
    char *p = mmap(NULL, 4 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) { perror("mmap"); return 1; }
    printf("tr_fault: touching 4 pages at %p\n", (void *)p);
    fflush(stdout);
    for (int i = 0; i < 4; i++) p[i * 4096] = 1;
    struct timespec t = { 0, 20 * 1000000 };
    nanosleep(&t, NULL);
    printf("tr_fault: done\n");
    return 0;
}
