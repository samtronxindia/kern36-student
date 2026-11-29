/* tr_bench [N]: time N (default 1000000) getpid() system calls and print the cost of one
 * in nanoseconds. Used to measure what kernel tracing costs when it is OFF (docs/tracing.md):
 * the number must not change measurably compared with a kernel without tracing. */
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include <sys/syscall.h>

static long now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000L + t.tv_nsec;
}

int main(int argc, char **argv) {
    long n = argc > 1 ? atol(argv[1]) : 1000000;
    long best = -1;
    for (int round = 0; round < 5; round++) {
        long t0 = now_ns();
        for (long i = 0; i < n; i++) syscall(SYS_getpid);
        long dt = now_ns() - t0;
        if (best < 0 || dt < best) best = dt;
    }
    /* the same loop without the system call, for comparison: user mode only */
    long ubest = -1;
    for (int round = 0; round < 5; round++) {
        volatile long sink = 0;
        long t0 = now_ns();
        for (long i = 0; i < n; i++) sink += i;
        long dt = now_ns() - t0;
        if (ubest < 0 || dt < ubest) ubest = dt;
    }
    printf("TRBENCH getpid n=%ld best_of_5 total_ns=%ld per_call_ns=%ld user_loop_ns=%ld\n",
           n, best, best / n, ubest / n);
    return 0;
}
