/* Scheduling POLICY interface. Owned by PROCESS CORE.
 *
 * The scheduler is split in two (OSTEP ch. 6-8 vocabulary):
 *  - MECHANISM (kernel/sched/sched.c): context switches, sleeping and waking, the timer
 *    interrupt, CPU-time accounting, the idle thread. It never decides WHO runs next.
 *  - POLICY (kernel/sched/policy_*.c): the ready queue(s). The mechanism tells the policy
 *    what happened to a process (it arrived, it blocked, it yielded, it was preempted, a
 *    timer tick went by) and asks it which process to run next.
 *
 * Rules every policy relies on:
 *  - The process that is RUNNING is never on a ready queue: pick_next() removes the process
 *    it returns, and the mechanism hands it back with yielded() or preempted() (still
 *    runnable) or blocked() (going to sleep; do NOT queue it).
 *  - enqueue() is for a process that becomes runnable from outside the CPU: a new process,
 *    or one woken from sleep. It may be called from an interrupt handler.
 *  - All callbacks run with interrupts disabled, so a policy needs no locking.
 *  - The idle thread is never given to the policy; pick_next() returns NULL when nothing is
 *    runnable and the mechanism runs the idle thread.
 *  - One timer tick is 1 ms (TIMER_HZ = 1000).
 *
 * Select a policy with the kernel command line option sched=default|rr|fifo|mlfq (default:
 * "default", a round robin that is not lab code; see policy_default.c). */
#ifndef KERNEL_SCHED_POLICY_H
#define KERNEL_SCHED_POLICY_H
#include <stdint.h>

struct proc;

/* Per-process scheduling state. The mechanism zeroes it when a process is created; after
 * that only the policy reads or writes it. */
struct sched_data {
    struct proc *next;      /* ready-queue link */
    int level;              /* priority level / queue number (0 = highest); reported by ps */
    int slice_left;         /* ticks left in the current time slice */
    uint64_t allot_used;    /* MLFQ: ticks used at the current level (Rule 4) */
    uint64_t boost_seen;    /* MLFQ: last priority boost this process has seen (Rule 5) */
};

struct sched_policy {
    const char *name;
    void (*init)(void);
    void (*enqueue)(struct proc *p);    /* p became runnable: new, or woken up */
    void (*yielded)(struct proc *p);    /* running p gave up the CPU but is still runnable */
    void (*preempted)(struct proc *p);  /* running p was preempted (tick() returned 1) */
    void (*blocked)(struct proc *p);    /* running p is going to sleep */
    struct proc *(*pick_next)(void);    /* remove and return the next process, or NULL */
    int (*tick)(struct proc *running);  /* every tick; return 1 to preempt `running` */
    int (*priority)(struct proc *p);    /* for ps (k36_procinfo.priority) */
};

/* The policy's view of a process. */
struct sched_data *sched_data(struct proc *p);
int proc_pid(const struct proc *p);     /* from <kernel/proc.h>, for trace output */
uint64_t timer_ticks(void);             /* from <kernel/timer.h> */

/* The policy the system boots with: round robin, 10 ms (kernel/sched/policy_default.c, a
 * prebuilt object in the students' tree). sched=rr|fifo|mlfq select the lab 4 policies. */
extern const struct sched_policy sched_policy_default;
extern const struct sched_policy sched_policy_rr;
extern const struct sched_policy sched_policy_fifo;
extern const struct sched_policy sched_policy_mlfq;

/* The FIFO queue helpers every policy uses (kernel/sched/sched.c). */
struct proc_queue { struct proc *head, *tail; int count; };
void pq_push(struct proc_queue *q, struct proc *p);   /* append at the tail */
struct proc *pq_pop(struct proc_queue *q);            /* remove the head, NULL if empty */
#endif
