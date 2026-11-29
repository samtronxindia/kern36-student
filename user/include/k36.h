/* k36.h - kern36 system call extensions (numbers >= 1000). On Linux these return -1/ENOSYS. */
#ifndef _K36_H
#define _K36_H
#include <stdint.h>
#include <stddef.h>
#define SYS_k36_procinfo 1000
#define SYS_k36_kinfo 1001
/* Must match struct k36_procinfo in kernel/include/kernel/proc.h. */
struct k36_procinfo {
    int32_t pid, ppid, pgid, sid;
    uint32_t uid, state;        /* 'R' running/runnable, 'S' sleeping, 'Z' zombie */
    uint64_t vm_bytes, rss_bytes, cpu_ms, start_ms;
    int32_t priority, tty;      /* controlling terminal: N for ttyN, 0 none */
    char name[32];
};
/* Fill *out for the index-th live process: 0, or -1 with errno ESRCH past the end. */
int k36_procinfo(int index, struct k36_procinfo *out);
/* Text dump number `what` into buf (see kernel/include/kernel/kinfo.h when it exists).
 * Returns the length or -1. */
long k36_kinfo(int what, char *buf, size_t cap);
/* 1 if running on kern36 (uname sysname), 0 otherwise (e.g. on the Linux build host). */
int k36_is_kern36(void);
#endif
