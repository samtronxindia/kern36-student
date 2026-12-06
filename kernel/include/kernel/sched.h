/* Sleeping, waking, locks and kernel threads. Implemented by PROCESS CORE. FROZEN signatures.
 * Read the concurrency model at the top of <kernel/proc.h> first. */
#ifndef KERNEL_SCHED_H
#define KERNEL_SCHED_H
#include <stdint.h>

struct proc;

/* A queue of sleeping processes. All-zero is a valid empty queue. */
struct wait_queue { struct proc *head, *tail; };

/* Put the current process to sleep on wq until woken. Standard use, safe against wakeups
 * from interrupt handlers:
 *
 *     uint64_t f = irq_save();
 *     while (!condition) {
 *         int r = wq_sleep(&wq, 1);      // called and returns with interrupts disabled
 *         if (r) { irq_restore(f); return r; }   // -EINTR
 *     }
 *     ...; irq_restore(f);
 *
 * interruptible != 0: returns -EINTR if a signal is pending (checked before sleeping and on
 * wake). Returns 0 on a normal wake. Always re-check the condition: wakeups can be spurious
 * and another process may have consumed what you waited for.
 * Before the scheduler runs (proc_current() == NULL) it halts until the next interrupt. */
int wq_sleep(struct wait_queue *wq, int interruptible);
/* interruptible == WQ_KILLABLE: only a FATAL signal ends the sleep early (-EINTR): SIGKILL,
 * or one not blocked whose action is the default "terminate" (Linux: TASK_KILLABLE), so
 * that a process asleep for something that may never come can still be killed; other
 * signals stay pending. ps and the load count it as uninterruptible ('D'), as Linux does. */
#define WQ_KILLABLE 2
/* As wq_sleep, also returning -ETIMEDOUT after timeout_ms. */
int wq_sleep_timeout(struct wait_queue *wq, int interruptible, uint64_t timeout_ms);
void wq_wake_one(struct wait_queue *wq);  /* safe from interrupt context */
void wq_wake_all(struct wait_queue *wq);  /* safe from interrupt context */

/* Sleeping mutual-exclusion lock (not for interrupt handlers). All-zero is unlocked. */
struct mutex { struct proc *owner; int locked; struct wait_queue wq; };
void mutex_lock(struct mutex *m);
int mutex_trylock(struct mutex *m); /* 1 if acquired */
void mutex_unlock(struct mutex *m);

/* Condition variable, used with a mutex exactly like pthread_cond_t. All-zero is valid. */
struct condvar { struct wait_queue wq; };
void cv_wait(struct condvar *cv, struct mutex *m);      /* releases m while asleep */
int cv_wait_intr(struct condvar *cv, struct mutex *m);  /* 0, or -EINTR (m is held again) */
void cv_signal(struct condvar *cv);
void cv_broadcast(struct condvar *cv);

void sched_yield_cpu(void);              /* let another runnable process run */
void sched_sleep_ms(uint64_t ms);        /* uninterruptible */

#define KTHREAD_PREEMPTIBLE 1u           /* may be preempted by the timer while in kernel mode */
/* Create a kernel thread (no user address space). Returns its pid or <0. */
int kthread_create(const char *name, void (*fn)(void *arg), void *arg, unsigned flags);

/* fn is called from the timer interrupt on every tick (TIMER_HZ). Max 8 hooks. */
int sched_tick_hook_register(void (*fn)(void));
#endif
