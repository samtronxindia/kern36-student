/* k36_labs.h - kern36 system calls added by the labs (numbers 1200-1249).
 * On Linux, or on a kern36 whose lab is not done yet, they return -1 with errno ENOSYS.
 *
 * Lab 3 worked example: this declaration is place 4 of the five places of a system call
 * (see kernel/syscall/sys_uptime.c); the wrapper is in user/libc/k36_labs.c. */
#ifndef _K36_LABS_H
#define _K36_LABS_H
#include <stddef.h>
#include <stdint.h>

#define SYS_k36_uptime_ms   1200
#define SYS_k36_getprocname 1201
#define SYS_k36_syscount    1202
#define SYS_k36_schedtrace  1210

/* Milliseconds since the kernel started (lab 3 worked example). */
long k36_uptime_ms(void);

/* Lab 3: copy the name of process pid (0 = the caller), with its NUL, into buf (len bytes).
 * Returns the name's length, or -1 with errno ESRCH (no such process), ERANGE (buf too
 * small) or EFAULT (bad buf). */
long k36_getprocname(int pid, char *buf, size_t len);

/* Lab 3 stretch: system calls the caller has made so far, this one included. */
long k36_syscount(void);

/* Lab 4: the scheduling trace. The kernel samples, on every timer tick (1 ms), which
 * process is on the CPU, and records runs of the same process as segments. */
struct k36_sched_seg {
    uint64_t start_ms;  /* tick (ms since boot) at which the segment started */
    uint32_t len_ms;    /* number of consecutive ticks */
    int32_t pid;        /* the process that ran (0 = idle: nothing was runnable) */
};
#define K36_TRACE_START 0   /* clear the trace and start recording */
#define K36_TRACE_STOP  1   /* stop recording */
#define K36_TRACE_READ  2   /* copy up to n segments to buf; returns how many there are */
long k36_schedtrace(int op, struct k36_sched_seg *buf, long n);
#endif
