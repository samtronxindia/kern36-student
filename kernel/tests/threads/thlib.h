/* thlib.h - helpers for the thread tests (kernel/tests/threads). These programs are linked
 * with kern36's own C library (user/libc: pthread.c, semaphore.c), so they test the kernel
 * (clone, futex, exit, signals) and the library together. They also run on a Linux host
 * (same system call ABI), which is how they were developed. Each test prints its checks
 * and exits 0 if all passed. */
#ifndef THLIB_H
#define THLIB_H
#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>

static int th_fails, th_checks;
#define CHECK(cond, ...) do {                                                            \
        th_checks++;                                                                     \
        if (!(cond)) {                                                                   \
            th_fails++;                                                                  \
            printf("  FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond);                     \
            printf(__VA_ARGS__);                                                         \
            printf("\n");                                                                \
        }                                                                                \
    } while (0)
#define NOTE(...) do { printf("  "); printf(__VA_ARGS__); printf("\n"); } while (0)

static inline int th_done(const char *name) {
    printf("%s: %d checks, %d failed\n", name, th_checks, th_fails);
    fflush(stdout);
    return th_fails ? 1 : 0;
}

static inline long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000;
}

static inline long raw(long n, long a, long b, long c, long d, long e, long f) {
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    register long r9 __asm__("r9") = f;
    long ret;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return ret;
}

/* The scheduling policy kern36 runs (from /proc-less kern36: argv or the environment the
 * runner sets: THTEST_SCHED=rr|fifo|mlfq; "linux" on a host). */
static inline const char *th_policy(void) {
    const char *p = getenv("THTEST_SCHED");
    return p ? p : "linux";
}
#endif
