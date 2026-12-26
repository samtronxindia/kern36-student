#ifndef KFS_KERNEL /* user-space test: empty in the kernel build (see wrap.sh) */
/* Time: sleep accuracy (nanosleep, clock_nanosleep relative and absolute), clocks,
 * argument errors, and that a sleeping process uses no CPU. */
#include "tlib.h"

struct timeval { long tv_sec, tv_usec; };

static long rt_ns(void) {
    struct timespec t;
    sc2(SYS_clock_gettime, CLOCK_REALTIME, &t);
    return t.tv_sec * 1000000000L + t.tv_nsec;
}

/* Add ms to CLOCK_REALTIME: clock_settime, or settimeofday if tod. */
static long rt_shift(long ms, int tod) {
    long ns = rt_ns() + ms * 1000000L;
    struct timespec t = { ns / 1000000000L, ns % 1000000000L };
    struct timeval tv = { t.tv_sec, t.tv_nsec / 1000 };
    return tod ? sc2(SYS_settimeofday, &tv, 0) : sc2(SYS_clock_settime, CLOCK_REALTIME, &t);
}

/* A child sleeps req_ms (on clk; absolute with flags 1) while the parent shifts the realtime
 * clock by shift_ms after 100 ms. Returns how long the child slept, in ms. */
static long shifted_sleep(int clk, int flags, long req_ms, long shift_ms, int tod) {
    long t0 = now_ms();
    long pid = t_fork();
    if (pid == 0) {
        struct timespec t = { 0, 0 };
        if (flags) sc2(SYS_clock_gettime, clk, &t);
        long ns = t.tv_sec * 1000000000L + t.tv_nsec + req_ms * 1000000L;
        t.tv_sec = ns / 1000000000L;
        t.tv_nsec = ns % 1000000000L;
        t_exit(sc4(SYS_clock_nanosleep, clk, flags, &t, 0) == 0 ? 0 : 1);
    }
    sleep_ms(100);
    CHECKEQ(rt_shift(shift_ms, tod), 0);
    int st = -1;
    CHECKEQ(t_wait4(pid, &st, 0), pid);
    CHECKEQ(st, 0);
    long ms = now_ms() - t0;
    CHECKEQ(rt_shift(-shift_ms, 0), 0);
    return ms;
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    long worst = 0;
    static const long req_ms[] = { 1, 10, 50, 100, 250 };
    for (unsigned i = 0; i < sizeof req_ms / sizeof req_ms[0]; i++) {
        for (int k = 0; k < 3; k++) {
            struct timespec ts = { req_ms[i] / 1000, (req_ms[i] % 1000) * 1000000 };
            long t0 = now_us();
            CHECKEQ(t_nanosleep(&ts, 0), 0);
            long us = now_us() - t0, late = us - req_ms[i] * 1000;
            if (late > worst) worst = late;
            CHECK(us >= req_ms[i] * 1000);              /* never early */
            CHECK(late < 20000);                         /* at most ~a tick or two late (TCG slack) */
            if (k == 0) tprintf("  nanosleep(%ld ms) took %ld us\n", req_ms[i], us);
        }
    }
    tprintf("  worst lateness %ld us\n", worst);

    /* clock_nanosleep: relative and TIMER_ABSTIME on both clocks */
    struct timespec now, ts = { 0, 50000000 };
    long t0 = now_us();
    CHECKEQ(sc4(SYS_clock_nanosleep, CLOCK_MONOTONIC, 0, &ts, 0), 0);
    CHECK(now_us() - t0 >= 50000);
    sc2(SYS_clock_gettime, CLOCK_MONOTONIC, &now);
    now.tv_nsec += 30000000;
    if (now.tv_nsec >= 1000000000) { now.tv_sec++; now.tv_nsec -= 1000000000; }
    t0 = now_us();
    CHECKEQ(sc4(SYS_clock_nanosleep, CLOCK_MONOTONIC, 1, &now, 0), 0);
    long el = now_us() - t0;
    CHECK(el >= 25000 && el < 60000);
    sc2(SYS_clock_gettime, CLOCK_REALTIME, &now);
    now.tv_sec -= 10;                                    /* in the past: returns at once */
    t0 = now_us();
    CHECKEQ(sc4(SYS_clock_nanosleep, CLOCK_REALTIME, 1, &now, 0), 0);
    CHECK(now_us() - t0 < 10000);

    /* Setting CLOCK_REALTIME moves the wake-up time of an absolute sleep on it, and of no
     * other sleep. */
    long ms = shifted_sleep(CLOCK_REALTIME, 1, 1000, 60000, 0);      /* past the deadline */
    CHECK(ms >= 100 && ms < 600);
    ms = shifted_sleep(CLOCK_REALTIME, 1, 1000, 60000, 1);           /* with settimeofday */
    CHECK(ms >= 100 && ms < 600);
    ms = shifted_sleep(CLOCK_REALTIME, 1, 600, -600, 0);             /* back: sleeps longer */
    CHECK(ms >= 1195 && ms < 1600);
    ms = shifted_sleep(CLOCK_REALTIME, 0, 600, 60000, 0);            /* relative: not moved */
    CHECK(ms >= 600 && ms < 1000);
    ms = shifted_sleep(CLOCK_MONOTONIC, 1, 600, 60000, 0);           /* another clock */
    CHECK(ms >= 600 && ms < 1000);

    /* clocks */
    struct timespec rt, mono;
    CHECKEQ(sc2(SYS_clock_gettime, CLOCK_REALTIME, &rt), 0);
    CHECK(rt.tv_sec > 1600000000L);                      /* after 2020: the RTC was read */
    struct timeval tv;
    CHECKEQ(sc2(SYS_gettimeofday, &tv, 0), 0);
    CHECK(tv.tv_sec - rt.tv_sec <= 1 && tv.tv_sec >= rt.tv_sec);
    long tt = 0;
    CHECK(sc1(SYS_time, &tt) == tt && tt >= rt.tv_sec);
    CHECKEQ(sc2(SYS_clock_gettime, CLOCK_MONOTONIC, &mono), 0);
    CHECKEQ(sc2(SYS_clock_gettime, 99, &mono), -EINVAL);
    CHECKEQ(sc2(SYS_clock_gettime, CLOCK_MONOTONIC, 0), -EFAULT);
    /* monotonic never goes backwards */
    long prev = now_us();
    int backwards = 0;
    for (int i = 0; i < 20000; i++) { long n = now_us(); if (n < prev) backwards++; prev = n; }
    CHECKEQ(backwards, 0);
    /* CPU-time clock advances while busy, not while sleeping */
    struct timespec c0, c1;
    sc2(SYS_clock_gettime, 2, &c0);
    sleep_ms(100);
    sc2(SYS_clock_gettime, 2, &c1);
    long slept_cpu = (c1.tv_sec - c0.tv_sec) * 1000 + (c1.tv_nsec - c0.tv_nsec) / 1000000;
    t0 = now_ms();
    while (now_ms() - t0 < 100) ;
    sc2(SYS_clock_gettime, 2, &c0);
    long busy_cpu = (c0.tv_sec - c1.tv_sec) * 1000 + (c0.tv_nsec - c1.tv_nsec) / 1000000;
    tprintf("  cpu time while sleeping 100 ms: %ld ms, while spinning 100 ms: %ld ms\n", slept_cpu, busy_cpu);
    CHECK(slept_cpu < 10);
    CHECK(busy_cpu > 50);

    /* CPU time accounting (kernel/proc/acct.c): wait4's rusage splits a child's CPU time
     * into user and system time, and includes the grandchildren the child waited for. */
    long ru[18];
    long pid = t_fork();
    if (pid == 0) {                                      /* user-mode computing */
        volatile unsigned long x = 0;                    /* (now_ms itself is a system call) */
        long s0 = now_ms();
        while (now_ms() - s0 < 200)
            for (int k = 0; k < 100000; k++) x += (unsigned long)k;
        sc1(SYS_exit, 0);
    }
    int st = -1;
    CHECKEQ(sc4(SYS_wait4, pid, &st, 0, ru), pid);
    long u1 = ru[0] * 1000 + ru[1] / 1000, s1 = ru[2] * 1000 + ru[3] / 1000;
    tprintf("  rusage of a child computing 200 ms: user %ld ms, system %ld ms\n", u1, s1);
    CHECK(u1 + s1 >= 100 && u1 + s1 <= 400);
    pid = t_fork();
    if (pid == 0) {                                      /* kernel-heavy: process-table scans */
        char pi[128];
        long s0 = now_ms();
        while (now_ms() - s0 < 200)
            for (int i = 0; sc2(SYS_k36_procinfo, i, pi) == 0; i++) ;
        sc1(SYS_exit, 0);
    }
    CHECKEQ(sc4(SYS_wait4, pid, &st, 0, ru), pid);
    long u2 = ru[0] * 1000 + ru[1] / 1000, s2 = ru[2] * 1000 + ru[3] / 1000;
    tprintf("  rusage of a child in system calls 200 ms: user %ld ms, system %ld ms\n", u2, s2);
    CHECK(s2 > u2);
    CHECK(u1 > s1);
    pid = t_fork();
    if (pid == 0) {                                      /* waits for a spinning grandchild */
        long g = t_fork();
        if (g == 0) {
            long s0 = now_ms();
            while (now_ms() - s0 < 150) ;
            sc1(SYS_exit, 0);
        }
        int gs;
        t_wait4(g, &gs, 0);
        sc1(SYS_exit, 0);
    }
    CHECKEQ(sc4(SYS_wait4, pid, &st, 0, ru), pid);
    long u3 = ru[0] * 1000 + ru[1] / 1000, s3 = ru[2] * 1000 + ru[3] / 1000;
    tprintf("  rusage including a waited-for grandchild spinning 150 ms: %ld ms\n", u3 + s3);
    CHECK(u3 + s3 >= 75);
    for (int i = 4; i < 18; i++) CHECKEQ(ru[i], 0);     /* the other fields stay zero */

    /* errors */
    struct timespec bad = { 0, 1000000000 };
    CHECKEQ(t_nanosleep(&bad, 0), -EINVAL);
    bad.tv_sec = -1; bad.tv_nsec = 0;
    CHECKEQ(t_nanosleep(&bad, 0), -EINVAL);
    CHECKEQ(t_nanosleep((void *)0, 0), -EFAULT);
    CHECKEQ(t_nanosleep((void *)0xffffffff80000000UL, 0), -EFAULT);
    /* sched_yield returns 0 */
    CHECKEQ(t_yield(), 0);
    return t_failures ? 1 : 0;
}
#endif
