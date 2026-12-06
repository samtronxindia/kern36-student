/* Processes: the interface other subsystems use. Implemented by PROCESS CORE (kernel/proc/,
 * kernel/sched/). struct proc itself is private to the process core. FROZEN signatures;
 * additions allowed.
 *
 * KERNEL CONCURRENCY MODEL (FROZEN, everything else relies on it):
 *  - One CPU. Code running in kernel mode on behalf of a process is NOT preempted by other
 *    processes: it keeps the CPU until it sleeps (wq_sleep, mutex_lock, cv_wait), yields, or
 *    returns to user mode. Timer preemption happens only on the way back to user mode, and in
 *    kernel threads created with KTHREAD_PREEMPTIBLE.
 *  - Interrupt handlers run whenever interrupts are enabled. A handler may wake sleepers and
 *    send signals, but must not sleep or touch the filesystem.
 *  - Therefore data shared only between processes needs no lock unless the code can sleep
 *    while the data is inconsistent; data shared with an interrupt handler is protected with
 *    irq_save()/irq_restore(). Disk I/O is polled and does not sleep.
 *  - User threads (kernel/proc/thread.c) change nothing here: each thread is a struct proc,
 *    and "a process" above means a thread when a process has several; the state its
 *    threads share in the kernel follows the same rules. */
#ifndef KERNEL_PROC_H
#define KERNEL_PROC_H
#include <stddef.h>
#include <stdint.h>
#include <bootinfo.h>

struct proc;

/* Called from kmain once the root filesystem is mounted: set up the scheduler, create PID 1
 * from the program named by "init=" on the kernel command line (default /sbin/init, then
 * /bin/init, then /bin/sh), and start scheduling. Does not return unless no init program
 * could be started, in which case kmain falls back to the built-in kernel shell. */
void userspace_start(const struct boot_info *bi);

struct proc *proc_current(void);          /* NULL before the scheduler runs */
int proc_pid(const struct proc *p);
int proc_tgid(const struct proc *p);       /* the PROCESS id (getpid) of a thread */
int proc_pgid(const struct proc *p);
int proc_sid(const struct proc *p);
const char *proc_name(const struct proc *p);

/* Credentials of a process. The first four fields are the milestone-3 layout; milestone 4
 * (users and privilege) added the saved set-user/group-IDs and the supplementary groups.
 * Rules for changing them: kernel/proc/cred.c; how the VFS uses them: kernel/fs/perm.c and
 * docs/security.md. "Root" means euid == 0 (there are no capabilities). */
#define CRED_NGROUPS_MAX 16
struct cred {
    uint32_t uid, gid, euid, egid;
    uint32_t suid, sgid;                 /* saved set-user-ID / set-group-ID (milestone 4) */
    uint32_t ngroups;                    /* supplementary groups in use (milestone 4) */
    uint32_t groups[CRED_NGROUPS_MAX];
};
/* The credentials of p; with p == NULL (boot, kernel shell, kernel threads) a static all-root
 * set. Never NULL. */
const struct cred *proc_cred(const struct proc *p);
/* Milestone 4 helpers (kernel/proc/cred.c). cred_current() = proc_cred(proc_current()). */
const struct cred *cred_current(void);
int cred_in_group(const struct cred *c, uint32_t gid);    /* egid or a supplementary group */
static inline int cred_is_root(const struct cred *c) { return c->euid == 0; }

/* Per-process I/O state (descriptor table, cwd, umask, controlling tty) belongs to the I/O
 * subsystem. The process core stores one opaque pointer per process and calls the io_proc_*
 * hooks in <kernel/fdtable.h> at fork, exec and exit. */
void *proc_io_state(struct proc *p);

/* Signals (Linux numbers). Safe from interrupt context. Return 0 or -ESRCH. */
int signal_send(int pid, int sig);
/* To the calling THREAD (a signal its own action caused: SIGPIPE from write/send), not
 * routed to some other thread of the process as signal_send does (POSIX, Linux). */
int signal_send_current(int sig);
int signal_send_pgrp(int pgid, int sig);
/* Nonzero if the current process has an unblocked signal waiting; blocking calls that were
 * woken for this reason return -EINTR. */
int signal_pending(void);
int signal_kill_pending(void);              /* SIGKILL is pending for the current thread */

/* Grading support (kernel/proc/watch.c). proc_watch_count(K36_WATCH_PIPE / _FORK / _DUP,
 * <kernel/uapi_labs.h>) counts one call of the current process if it is watched by the
 * grader (k36_watch); it costs one test otherwise. */
void proc_watch_count(int what);
/* Per-process lab switches, inherited by fork and kept by exec. PROC_LAB_PIPEBUF: pipes
 * created by this process use the student's lab 6 buffer (like pipebuf=lab, for one
 * command tree only; set with `lab6test --pipebuf CMD`). */
#define PROC_LAB_PIPEBUF 1u
void proc_set_labflags(unsigned flags);
int proc_has_labflags(unsigned flags);         /* 1 if the current process has all of them */

/* Addition (kernel/proc/acct.c): the 1, 5 and 15 minute load averages in sysinfo(2)'s
 * fixed point (16 fraction bits), and the text of k36_kinfo(K36_KINFO_CPUSTAT or
 * K36_KINFO_PROCSTAT) in a kmalloc'ed buffer (NULL if out of memory; *len = its length). */
void proc_loadavg(uint64_t out[3]);
char *proc_kinfo_text(int what, size_t *len);

/* k36_procinfo(index, out): fills *out for the index-th live process, returns 0, or
 * -ESRCH when index is past the end. */
struct k36_procinfo {
    int32_t pid, ppid, pgid, sid;
    uint32_t uid, state;        /* state: 'R' running/runnable, 'S' sleeping, 'Z' zombie */
    uint64_t vm_bytes, rss_bytes, cpu_ms, start_ms;
    int32_t priority, tty;      /* scheduler-defined priority; tty 1 if it has the console */
    char name[32];
};
#endif
