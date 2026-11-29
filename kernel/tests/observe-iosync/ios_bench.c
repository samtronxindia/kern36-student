/* ios_bench [N]: N getpid() calls, prints the time of one in ns. Run under QEMU with
 * -icount shift=0 (one guest instruction = 1 ns) it counts the instructions of one call:
 * the number must be the same as before the iosync hooks (docs/observe-iosync.md). */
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
    long n = argc > 1 ? atol(argv[1]) : 100000, best = -1;
    for (int r = 0; r < 5; r++) {
        long t0 = now_ns();
        for (long i = 0; i < n; i++) syscall(SYS_getpid);
        long dt = now_ns() - t0;
        if (best < 0 || dt < best) best = dt;
    }
    printf("IOSBENCH getpid n=%ld per_call_ns=%ld\n", n, best / n);
    return 0;
}
