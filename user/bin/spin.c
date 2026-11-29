/* spin - a CPU-bound process for scheduler experiments.
 *   spin [SECONDS] [NAME]   counts as fast as it can for SECONDS (default 5) of wall time,
 *   printing its progress every second. Run several at once ("spin 10 a & spin 10 b &")
 *   and compare their counts, or watch them with ps. */
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static long long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

int main(int argc, char **argv) {
    int secs = argc > 1 ? atoi(argv[1]) : 5;
    const char *name = argc > 2 ? argv[2] : "spin";
    long long start = now_ms(), next = start + 1000, count = 0;
    volatile unsigned long x = 0;   /* written only: it exists to keep the CPU busy */
    (void)x;
    for (;;) {
        for (int i = 0; i < 100000; i++) x += (unsigned long)i;
        count++;
        long long t = now_ms();
        if (t >= next) {
            printf("%s (pid %d): %lld rounds after %lld s\n", name, getpid(), count, (t - start) / 1000);
            fflush(stdout);
            next += 1000;
        }
        if (t - start >= secs * 1000LL) break;
    }
    struct timespec cpu;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &cpu);
    printf("%s (pid %d): done, %lld rounds, %ld ms of CPU in %lld ms\n", name, getpid(), count,
           cpu.tv_sec * 1000 + cpu.tv_nsec / 1000000, now_ms() - start);
    return 0;
}
