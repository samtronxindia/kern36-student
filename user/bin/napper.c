/* napper - an "interactive" process for scheduler experiments: it sleeps most of the time
 * and works briefly when it wakes up, like a program waiting for keystrokes.
 *   napper [ROUNDS] [SLEEP_MS] [WORK_MS]   (defaults 20, 100, 2)
 * It reports how late each wake-up was: run it next to some "spin" processes and compare
 * scheduling policies (round robin vs. MLFQ). */
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static long long now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000LL + t.tv_nsec / 1000;
}

int main(int argc, char **argv) {
    int rounds = argc > 1 ? atoi(argv[1]) : 20;
    int sleep_ms = argc > 2 ? atoi(argv[2]) : 100;
    int work_ms = argc > 3 ? atoi(argv[3]) : 2;
    long long worst = 0, total = 0;
    volatile unsigned long x = 0;   /* written only: it exists to keep the CPU busy */
    (void)x;
    for (int r = 0; r < rounds; r++) {
        long long before = now_us();
        struct timespec ts = { sleep_ms / 1000, (sleep_ms % 1000) * 1000000L };
        nanosleep(&ts, 0);
        long long late = now_us() - before - sleep_ms * 1000LL;
        if (late > worst) worst = late;
        total += late;
        long long until = now_us() + work_ms * 1000LL;
        while (now_us() < until) x++;
        printf("napper (pid %d): round %2d woke %lld us late\n", getpid(), r + 1, late);
        fflush(stdout);
    }
    printf("napper: average lateness %lld us, worst %lld us\n", rounds ? total / rounds : 0, worst);
    return 0;
}
