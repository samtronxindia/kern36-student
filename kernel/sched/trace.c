/* The scheduling trace for lab 4 (labs/lab4): which process was on the CPU, millisecond
 * by millisecond. Not a policy and not lab code: it works the same under every policy.
 *
 * A timer-tick hook (sched_tick_hook_register) looks at the running process on every tick
 * (1 ms) and extends the current segment or starts a new one, so a CPU-bound job that runs
 * for 10 ms becomes ONE segment {start, 10 ms, pid}. That is exactly what the Gantt charts
 * of OSTEP chapters 7 and 8 show, at 1 ms resolution. User space reads it with
 *     k36_schedtrace(K36_TRACE_START | STOP | READ, buf, n)   (user/include/k36_labs.h)
 * and user/bin/workload + user/bin/schedviz turn it into response and turnaround times
 * and an ASCII chart. */
#include <stdint.h>
#include <kernel/io.h>
#include <kernel/kerrno.h>
#include <kernel/proc.h>
#include <kernel/sched.h>
#include <kernel/timer.h>
#include <kernel/uaccess.h>

struct sched_seg {          /* = struct k36_sched_seg in user/include/k36_labs.h */
    uint64_t start_ms;
    uint32_t len_ms;
    int32_t pid;
};

#define TRACE_MAX 8192      /* segments; recording stops when the buffer is full */
static struct sched_seg segs[TRACE_MAX];
static volatile int nsegs;
static volatile int recording;
static int hooked;

/* Timer interrupt context: no sleeping, interrupts are off. */
static void trace_tick(void) {
    if (!recording)
        return;
    struct proc *p = proc_current();
    int pid = p ? proc_pid(p) : 0;
    uint64_t now = timer_ticks();
    int n = nsegs;
    if (n > 0 && segs[n - 1].pid == pid && segs[n - 1].start_ms + segs[n - 1].len_ms == now) {
        segs[n - 1].len_ms++;
        return;
    }
    if (n == TRACE_MAX) {
        recording = 0;
        return;
    }
    segs[n].start_ms = now;
    segs[n].len_ms = 1;
    segs[n].pid = pid;
    nsegs = n + 1;
}

long sys_k36_schedtrace(long op, long ubuf, long n, long a3, long a4, long a5) {
    (void)a3; (void)a4; (void)a5;
    if (op == 0) {                          /* START */
        uint64_t f = irq_save();
        if (!hooked) {
            if (sched_tick_hook_register(trace_tick) < 0) {
                irq_restore(f);
                return -EAGAIN;
            }
            hooked = 1;
        }
        nsegs = 0;
        recording = 1;
        irq_restore(f);
        return 0;
    }
    if (op == 1) {                          /* STOP */
        recording = 0;
        return nsegs;
    }
    if (op == 2) {                          /* READ */
        if (n < 0)
            return -EINVAL;
        int count = nsegs;
        long copy = n < count ? n : count;
        if (copy > 0 && copy_to_user((void *)ubuf, segs, (size_t)copy * sizeof segs[0]) < 0)
            return -EFAULT;
        return count;
    }
    return -EINVAL;
}
