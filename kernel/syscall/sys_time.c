/* Time and sleeping: time, gettimeofday, clock_gettime, nanosleep, clock_nanosleep,
 * sched_yield. Process core.
 *
 * CLOCK_MONOTONIC = timer_ns() (nanoseconds since the timer started).
 * CLOCK_REALTIME  = vfs_now_ns(): the CMOS RTC read once at first use + timer_ns(). Root may
 *                   set it with settimeofday or clock_settime (milestone 4); the CMOS clock
 *                   itself is not written, so a reboot brings the old time back. */
#include <kernel/kerrno.h>
#include <kernel/proc_internal.h>
#include <kernel/timer.h>
#include <kernel/uaccess.h>
#include <kernel/vfs.h>

struct k_timespec { int64_t sec, nsec; };
struct k_timeval  { int64_t sec, usec; };

#define CLOCK_REALTIME           0
#define CLOCK_MONOTONIC          1
#define CLOCK_PROCESS_CPUTIME_ID 2
#define CLOCK_THREAD_CPUTIME_ID  3
#define CLOCK_MONOTONIC_RAW      4
#define CLOCK_REALTIME_COARSE    5
#define CLOCK_MONOTONIC_COARSE   6
#define CLOCK_BOOTTIME           7
#define TIMER_ABSTIME 1
#define NS 1000000000LL

static int clock_ns(long clk, uint64_t *out) {
    switch (clk) {
    case CLOCK_REALTIME: case CLOCK_REALTIME_COARSE: *out = vfs_now_ns(); return 0;
    case CLOCK_MONOTONIC: case CLOCK_MONOTONIC_RAW: case CLOCK_MONOTONIC_COARSE: case CLOCK_BOOTTIME:
        *out = timer_ns(); return 0;
    case CLOCK_THREAD_CPUTIME_ID:               /* the calling thread's own CPU time */
        *out = cur_proc->cpu_ticks * (NS / TIMER_HZ); return 0;
    case CLOCK_PROCESS_CPUTIME_ID: {            /* all threads of the process together */
        uint64_t ticks, u, s;
        thread_group_times(cur_proc, &ticks, &u, &s);
        *out = ticks * (NS / TIMER_HZ);
        return 0;
    }
    default: return -EINVAL;
    }
}

long sys_clock_gettime(long clk, long uts, long c, long d, long e, long f) {
    (void)c; (void)d; (void)e; (void)f;
    uint64_t ns;
    int r = clock_ns(clk, &ns);
    if (r) return r;
    struct k_timespec ts = { (int64_t)(ns / NS), (int64_t)(ns % NS) };
    return copy_to_user((void *)uts, &ts, sizeof ts) < 0 ? -EFAULT : 0;
}

long sys_gettimeofday(long utv, long utz, long c, long d, long e, long f) {
    (void)c; (void)d; (void)e; (void)f;
    uint64_t ns = vfs_now_ns();
    if (utv) {
        struct k_timeval tv = { (int64_t)(ns / NS), (int64_t)(ns % NS / 1000) };
        if (copy_to_user((void *)utv, &tv, sizeof tv) < 0) return -EFAULT;
    }
    if (utz && clear_user((void *)utz, 8) < 0) return -EFAULT;   /* struct timezone: UTC */
    return 0;
}

long sys_time(long utloc, long b, long c, long d, long e, long f) {
    (void)b; (void)c; (void)d; (void)e; (void)f;
    int64_t t = (int64_t)(vfs_now_ns() / NS);
    if (utloc && copy_to_user((void *)utloc, &t, sizeof t) < 0) return -EFAULT;
    return t;
}

static int read_ts(long uts, uint64_t *ns) {
    struct k_timespec ts;
    if (copy_from_user(&ts, (const void *)uts, sizeof ts) < 0) return -EFAULT;
    if (ts.sec < 0 || ts.nsec < 0 || ts.nsec >= NS) return -EINVAL;
    if (ts.sec > (int64_t)(((uint64_t)1 << 62) / NS)) ts.sec = (int64_t)(((uint64_t)1 << 62) / NS);
    *ns = (uint64_t)ts.sec * NS + (uint64_t)ts.nsec;
    return 0;
}

/* Sleep until the monotonic deadline; -EINTR (with the time left) if a signal arrives. */
static long sleep_ns(uint64_t deadline, long urem) {
    for (;;) {
        int r = sleep_until(NULL, 1, deadline);
        if (r == -ETIMEDOUT) return 0;
        if (r == -EINTR) {
            if (urem) {
                uint64_t now = timer_ns(), left = deadline > now ? deadline - now : 0;
                struct k_timespec ts = { (int64_t)(left / NS), (int64_t)(left % NS) };
                if (copy_to_user((void *)urem, &ts, sizeof ts) < 0) return -EFAULT;
            }
            return -EINTR;
        }
    }
}

long sys_nanosleep(long ureq, long urem, long c, long d, long e, long f) {
    (void)c; (void)d; (void)e; (void)f;
    uint64_t ns;
    int r = read_ts(ureq, &ns);
    if (r) return r;
    return sleep_ns(timer_ns() + ns, urem);
}

/* Processes in an absolute sleep on CLOCK_REALTIME. Setting that clock moves their wake-up
 * time, so set_realtime wakes them all and each works it out again. */
static struct wait_queue realtime_wq;

static void set_realtime(uint64_t ns) {
    vfs_set_now_ns(ns);
    wq_wake_all(&realtime_wq);
}

/* Sleep until CLOCK_REALTIME reads ns, also if the clock is set meanwhile. Kernel code is
 * not preempted, so the clock cannot be set between the reading and the sleep. */
static long sleep_until_realtime(uint64_t ns) {
    for (;;) {
        uint64_t now = vfs_now_ns();
        if (now >= ns) return 0;
        if (sleep_until(&realtime_wq, 1, timer_ns() + (ns - now)) == -EINTR) return -EINTR;
    }
}

long sys_clock_nanosleep(long clk, long flags, long ureq, long urem, long e, long f) {
    (void)e; (void)f;
    uint64_t ns, now;
    if (clk == CLOCK_THREAD_CPUTIME_ID || clk == CLOCK_PROCESS_CPUTIME_ID) return -EINVAL;
    int r = clock_ns(clk, &now);
    if (r) return r;
    if ((r = read_ts(ureq, &ns))) return r;
    if (!(flags & TIMER_ABSTIME)) return sleep_ns(timer_ns() + ns, urem);
    if (clk == CLOCK_REALTIME || clk == CLOCK_REALTIME_COARSE) return sleep_until_realtime(ns);
    return ns > now ? sleep_ns(ns, 0) : 0;       /* the other clocks are timer_ns() itself */
}

long sys_sched_yield(long a, long b, long c, long d, long e, long f) {
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
    sched_yield_cpu();
    return 0;
}

/* ---- setting the clock (milestone 4: root only) ------------------------------------------ */

long sys_clock_settime(long clk, long uts, long c, long d, long e, long f) {
    (void)c; (void)d; (void)e; (void)f;
    struct k_timespec ts;
    if (clk != CLOCK_REALTIME) return -EINVAL;       /* the monotonic clocks cannot be set */
    if (copy_from_user(&ts, (const void *)uts, sizeof ts) < 0) return -EFAULT;
    if (ts.sec < 0 || ts.nsec < 0 || ts.nsec >= NS) return -EINVAL;
    if (cur_proc->cred.euid != 0) return -EPERM;
    set_realtime((uint64_t)ts.sec * NS + (uint64_t)ts.nsec);
    return 0;
}

long sys_settimeofday(long utv, long utz, long c, long d, long e, long f) {
    (void)utz; (void)c; (void)d; (void)e; (void)f;
    if (cur_proc->cred.euid != 0) return -EPERM;
    if (!utv) return 0;                              /* time zone only: ignored (UTC) */
    struct k_timeval tv;
    if (copy_from_user(&tv, (const void *)utv, sizeof tv) < 0) return -EFAULT;
    if (tv.sec < 0 || tv.usec < 0 || tv.usec >= 1000000) return -EINVAL;
    set_realtime((uint64_t)tv.sec * NS + (uint64_t)tv.usec * 1000);
    return 0;
}
