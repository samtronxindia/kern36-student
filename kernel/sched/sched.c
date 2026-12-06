/* Scheduler MECHANISM: context switching, the idle thread, timer-driven preemption, sleep
 * and wake-up, wait queues, kernel threads, tick hooks. Which process runs next is decided
 * by the POLICY behind <kernel/sched_policy.h> (policy_rr.c, policy_fifo.c, policy_mlfq.c).
 *
 * Concurrency (see <kernel/proc.h>): one CPU; kernel code is not preempted except in
 * KTHREAD_PREEMPTIBLE threads; everything here that an interrupt handler can also touch
 * (ready queues, wait queues, process states) is manipulated with interrupts disabled.
 * sched_switch() is always entered with IF=0 and returns with IF=0.
 *
 * Tracing (kernel/trace/): with tracing on, the mechanism reports what happens to every
 * process (it becomes ready, is picked, stops running and why) through the trace_sched_*
 * hooks, here and not in the policies, so the events are the same under every policy.
 * Pacing (slow motion and single steps, docs/tracing.md section 12) needs the mechanism
 * too: see "pacing" below. */
#define K36_TRACE_KERNEL
#include "../../user/include/k36_trace.h"
#include <kernel/io.h>
#include <kernel/kerrno.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/proc_internal.h>
#include <kernel/string.h>
#include <kernel/fdtable.h>
#include <kernel/timer.h>
#include <kernel/trace.h>

struct proc *cur_proc;              /* NULL until sched_start */
volatile int need_resched;          /* set by the tick (or a wakeup); acted on before user return */
static struct proc *idle_proc;
static const struct sched_policy *pol = &sched_policy_default; /* labs: see policy_default.c */
static struct proc *switch_prev;    /* the process we just switched away from */
static uint64_t next_deadline_ns = ~0ULL;   /* earliest sleep timeout */
static void (*tick_hooks[8])(void);
static int ntick_hooks;
static uint64_t ready_counter;      /* numbers the moments processes join the ready queue */
static int pol_preempt;             /* the policy's tick() asked to preempt the running process */
static const struct sched_policy *const all_policies[] = {
    &sched_policy_default, &sched_policy_rr, &sched_policy_fifo, &sched_policy_mlfq };

/* Pacing state (only used while trace_pace is set or pol_cur is not NULL). */
static struct proc *pol_cur;        /* the process the POLICY thinks is running while it has
                                     * lent the CPU to the tracer or is held at a safe point */
static struct proc *defer_head, *defer_tail;   /* woke up during a hold: not queued yet */
static int ndeferred;
static int owner_ready;             /* the pacing owner is runnable (it is never queued) */
static uint64_t owner_skip_until;   /* ... but lets the policy run until this tick */
static int owner_ran;               /* ticks the owner has run since it was last picked */
#define OWNER_SLICE 10              /* ms the owner may run before the policy gets a turn */

struct sched_data *sched_data(struct proc *p) { return &p->sd; }
const struct sched_policy *sched_current_policy(void) { return pol; }
struct proc *sched_idle(void) { return idle_proc; }

void pq_push(struct proc_queue *q, struct proc *p) {
    p->sd.next = NULL;
    if (q->tail) q->tail->sd.next = p; else q->head = p;
    q->tail = p;
    q->count++;
}

struct proc *pq_pop(struct proc_queue *q) {
    struct proc *p = q->head;
    if (!p) return NULL;
    q->head = p->sd.next;
    if (!q->head) q->tail = NULL;
    p->sd.next = NULL;
    q->count--;
    return p;
}

/* Can policy p run anything at all? A lab 4 policy that is still the starter code (or one
 * that loses every job) never returns a queued process from pick_next(), and booting with
 * it would hang the machine before init prints anything. Queue one dummy process that never
 * runs, ask for it back, then reset the policy. All callbacks are pure bookkeeping (they
 * run with interrupts disabled and must not sleep), so this is safe before scheduling
 * starts. */
static int policy_can_pick(const struct sched_policy *p) {
    static struct proc dummy;
    memset(&dummy, 0, sizeof dummy);
    dummy.pid = -1;
    dummy.state = P_RUNNABLE;
    p->init();
    p->enqueue(&dummy);
    struct proc *got = p->pick_next();
    p->init();
    return got == &dummy;
}

void sched_init(const char *name) {
    const struct sched_policy *const *all = all_policies;
    pol = &sched_policy_default;
    if (name && *name) {
        int found = 0;
        for (unsigned i = 0; i < sizeof all_policies / sizeof all_policies[0]; i++)
            if (!strcmp(name, all[i]->name)) { pol = all[i]; found = 1; }
        if (!found) kprintf("sched: unknown policy '%s', using %s\n", name, pol->name);
    }
    if (pol != &sched_policy_default && !policy_can_pick(pol)) {
        /* The lab 4 grader looks for this line ("cannot run any process"). */
        kprintf("sched: policy %s cannot run any process: %s_pick_next() returned nothing although a "
                "process was queued (still the starter code?). Using %s instead.\n",
                pol->name, pol->name, sched_policy_default.name);
        pol = &sched_policy_default;
    }
    pol->init();
    kprintf("sched: policy %s, tick %u Hz\n", pol->name, TIMER_HZ);
}

/* ---- pacing --------------------------------------------------------------------------
 * While the owner of a tracing session has pacing on (trace_pace, docs/tracing.md 12):
 *  - the owner (the tracer) is scheduled OUTSIDE the policy: when it wakes up it is not
 *    queued (owner_ready), and the process that is running when the tracer wants the CPU
 *    does not tell the policy anything either: it LENDS the CPU (pol_cur) and gets it back
 *    as if nothing had happened. The policy, its queues and its time slices never see the
 *    tracer, so watching does not change what is watched. The owner may run OWNER_SLICE
 *    ms at a time before the policy gets a turn, so a busy tracer cannot starve anybody.
 *  - while the system is held (trace_held) the policy is frozen: the process on the CPU
 *    stops at its next safe point (user_return_work or kernel_return_work, where it holds
 *    no kernel lock) the same way, by lending the CPU; nothing is picked; processes that
 *    wake up wait on a deferred list and are handed to the policy, in order, at the
 *    release. Only the tracer and the idle thread run; interrupts are handled as always.
 * With pacing off and nothing lent, none of this code runs. */

static void note_ready(struct proc *p) { p->ready_seq = ++ready_counter; }

static struct proc *pace_pick(struct proc *prev, int *from_policy) {
    struct proc *o = trace_pace ? trace_pace_owner : NULL;
    *from_policy = 0;
    if (o && owner_ready && o->state == P_RUNNABLE &&
        (trace_held || timer_ticks() >= owner_skip_until)) {
        owner_ready = 0;
        if (o != prev) owner_ran = 0;
        return o;
    }
    if (trace_held) return idle_proc;
    if (pol_cur) {
        struct proc *a = pol_cur;
        pol_cur = NULL;
        if (a->state == P_RUNNABLE) return a;          /* the lender gets the CPU back */
    }
    *from_policy = 1;
    struct proc *n = pol->pick_next();
    if (!n && o && owner_ready && o->state == P_RUNNABLE) {
        owner_ready = 0;                               /* nobody else wants the CPU */
        *from_policy = 0;
        return o;
    }
    return n;
}

/* p (the process on the CPU) reached a safe point with need_resched set, pacing on or a
 * process lending the CPU. */
static void pace_preempt(struct proc *p) {
    if (p != idle_proc) {
        if (trace_pace && p == trace_pace_owner) {
            owner_ready = 1;
        } else if (pol_preempt || (pol_cur && pol_cur != p)) {
            /* A real preemption by the policy; or p runs on time lent by pol_cur (the
             * tracer, just after pacing went off): queue it, the lender comes back. */
            if (__builtin_expect(trace_on, 0) && pol_preempt) trace_sched_stop(p, K36TR_STOP_PREEMPT);
            note_ready(p);
            pol->preempted(p);
        } else {
            pol_cur = p;                               /* lend the CPU (or be held) */
        }
    }
    sched_switch();
}

/* The trace core released a hold (IF=0): give the deferred processes to the policy in
 * the order they woke up. Returns how many there were. */
int sched_pace_release(void) {
    int n = 0;
    struct proc *p;
    while ((p = defer_head)) {
        defer_head = p->pace_next;
        p->pace_next = NULL;
        p->pace_deferred = 0;
        if (p->state == P_RUNNABLE) { note_ready(p); pol->enqueue(p); }
        n++;
    }
    defer_tail = NULL;
    ndeferred = 0;
    need_resched = 1;
    return n;
}

/* Pacing went off (IF=0, trace_pace_owner still set): the owner goes back under the
 * policy. A process that lent the CPU gets it back at the next switch (pol_cur). */
void sched_pace_off(void) {
    sched_pace_release();
    struct proc *o = trace_pace_owner;
    if (owner_ready) {
        owner_ready = 0;
        if (o && o != cur_proc && o->state == P_RUNNABLE) { note_ready(o); pol->enqueue(o); }
    }
}

struct proc *sched_pace_parked(void) { return pol_cur; }
int sched_pace_deferred(void) { return ndeferred; }

/* Run time policy switch (K36TR_SETSCHED, root): the processes waiting in the old
 * policy's queues move to the new one in the order they joined. IF any. */
int sched_set_policy(const char *name) {
    static struct proc *list[NPROC];
    const struct sched_policy *np = NULL;
    for (unsigned i = 0; i < sizeof all_policies / sizeof all_policies[0]; i++)
        if (!strcmp(name, all_policies[i]->name)) np = all_policies[i];
    if (!np) return -EINVAL;
    uint64_t f = irq_save();
    if (np == pol) { irq_restore(f); return 0; }
    if (trace_held) { irq_restore(f); return -16; }   /* -EBUSY */
    if (np != &sched_policy_default && !policy_can_pick(np)) { irq_restore(f); return -EINVAL; }
    int n = 0;
    for (int i = 0; i < NPROC; i++) {
        struct proc *q = proc_table[i];
        if (!q || q->state != P_RUNNABLE || q == cur_proc || q == idle_proc || q == pol_cur ||
            q->pace_deferred || (trace_pace && q == trace_pace_owner && owner_ready))
            continue;
        int k = n++;                                   /* insertion sort by ready_seq */
        while (k > 0 && list[k - 1]->ready_seq > q->ready_seq) { list[k] = list[k - 1]; k--; }
        list[k] = q;
    }
    pol = np;
    pol->init();
    for (int k = 0; k < n; k++) pol->enqueue(list[k]);
    irq_restore(f);
    kprintf("sched: policy switched to %s (%d waiting processes moved)\n", pol->name, n);
    return 0;
}

/* ---- the switch ------------------------------------------------------------------- */

/* Switch to whatever the policy picks (or idle). The caller has already told the policy
 * what happens to the current process (yielded / preempted / blocked / exited). */
void sched_switch(void) {
    struct proc *prev = cur_proc;
    struct proc *next;
    int from_policy = 1;
    if (__builtin_expect(trace_pace || pol_cur, 0)) next = pace_pick(prev, &from_policy);
    else next = pol->pick_next();
    if (!next) {
        if (prev->state == P_RUNNABLE && prev != idle_proc) {
            /* The policy gave the current process nothing back (e.g. FIFO yield with an
             * empty queue cannot happen, but be robust): keep running it. */
            next = prev;
        } else {
            next = idle_proc;
        }
    }
    need_resched = 0;
    pol_preempt = 0;
    if (__builtin_expect(trace_on, 0)) trace_sched_run(prev, next, from_policy);
    if (next == prev) return;

    /* Per-process CPU state that switch_context does not cover. */
    fpu_save(prev->fpu);
    as_switch(next->as);                    /* CR3: next's page tables (kernel's for kthreads) */
    cpu_set_kernel_stack(next->kstack_top); /* TSS.RSP0 + syscall stack */
    arch_set_fs_base(next->fs_base);
    arch_set_gs_base(next->gs_base);
    fpu_restore(next->fpu);

    if (__builtin_expect(trace_on, 0)) trace_switch(prev, next);   /* kernel/trace */
    switch_prev = prev;
    cur_proc = next;
    switch_context(&prev->ctx_rsp, next->ctx_rsp);
    /* ... some time later, another process switched back to us. */
    sched_finish_switch();
}

/* Runs on the new process's stack right after every switch (and first in the trampolines):
 * free the process we left if it was a dead kernel thread or auto-reaped child, whose
 * kernel stack could not be freed while it was still running on it. */
void sched_finish_switch(void) {
    struct proc *prev = switch_prev;
    switch_prev = NULL;
    if (prev && prev->state == P_DEAD) proc_free(prev);
}

void sched_preempt(void) {
    struct proc *p = cur_proc;
    if (!p) { need_resched = 0; return; }
    if (__builtin_expect(trace_pace || pol_cur, 0)) { pace_preempt(p); return; }
    if (p != idle_proc) {
        if (__builtin_expect(trace_on, 0)) trace_sched_stop(p, K36TR_STOP_PREEMPT);
        note_ready(p);
        pol->preempted(p);
    }
    sched_switch();
}

void sched_block_exit(void) {
    if (__builtin_expect(trace_on, 0)) trace_sched_stop(cur_proc, K36TR_STOP_EXIT);
    sched_switch();
    panic("sched: exited process %d was scheduled again", cur_proc->pid);
}

void sched_make_runnable(struct proc *p) {
    uint64_t f = irq_save();
    if (p->state == P_SLEEPING || p->state == P_EMBRYO) {
        int why = p->state == P_EMBRYO ? K36TR_READY_NEW : p->timed_out ? K36TR_READY_TIMEOUT
                                                                         : K36TR_READY_WOKEN;
        p->state = P_RUNNABLE;
        if (__builtin_expect(trace_pace, 0) && p == trace_pace_owner) {
            owner_ready = 1;                    /* pacing: the tracer is never queued */
            need_resched = 1;
        } else if (__builtin_expect(trace_held, 0)) {
            p->pace_deferred = 1;               /* held: the policy hears of it at the release */
            p->pace_next = NULL;
            if (defer_tail) defer_tail->pace_next = p; else defer_head = p;
            defer_tail = p;
            ndeferred++;
        } else {
            note_ready(p);
            pol->enqueue(p);
        }
        if (__builtin_expect(trace_on, 0)) trace_sched_ready(p, why);
        if (cur_proc == idle_proc) need_resched = 1;
    }
    irq_restore(f);
}

/* The boot thread becomes the idle thread: it runs only when nothing else can. */
void sched_start(struct proc *idle) {
    irq_disable();
    idle_proc = idle;
    cur_proc = idle;
    for (;;) {
        irq_disable();
        sched_switch();
        __asm__ volatile("sti; hlt" ::: "memory"); /* STI's one-instruction shadow: no lost wakeup */
    }
}

/* ---- kernel-mode preemption (KTHREAD_PREEMPTIBLE) -------------------------------- */

void kernel_return_work(struct interrupt_frame *f) {
    struct proc *p = cur_proc;
    if (!need_resched || !p || p == idle_proc || !p->kthread || !(p->kflags & KTHREAD_PREEMPTIBLE))
        return;
    if (!(f->rflags & 0x200)) return;       /* it had interrupts off: not a safe point */
    sched_preempt();
}

/* ---- timer tick (interrupt context) ------------------------------------------------ */

static void wake_timeouts(uint64_t now) {
    uint64_t next = ~0ULL;
    for (int i = 0; i < NPROC; i++) {
        struct proc *p = proc_table[i];
        if (!p || p->state != P_SLEEPING || !p->wake_at_ns) continue;
        if (p->wake_at_ns <= now) {
            p->timed_out = 1;
            p->wake_at_ns = 0;
            if (p->wq) {                     /* unlink from its wait queue */
                struct proc **pp = &p->wq->head, *prev = NULL;
                while (*pp && *pp != p) { prev = *pp; pp = &(*pp)->wq_next; }
                if (*pp) { *pp = p->wq_next; if (p->wq->tail == p) p->wq->tail = prev; }
                p->wq = NULL;
            }
            sched_make_runnable(p);
        } else if (p->wake_at_ns < next) {
            next = p->wake_at_ns;
        }
    }
    next_deadline_ns = next;
}

void sched_timer_tick(void) {
    struct proc *p = cur_proc;
    if (!p) return;
    p->cpu_ticks++;
    proc_account_tick(p);   /* user/system/idle split and load average (kernel/proc/acct.c) */
    if (__builtin_expect(trace_pace, 0)) {
        if (p == trace_pace_owner) {           /* the tracer: outside the policy */
            if (++owner_ran >= OWNER_SLICE && !trace_held) {
                owner_ran = 0;
                owner_skip_until = timer_ticks() + OWNER_SLICE;
                need_resched = 1;
            }
        } else if (owner_ready && (trace_held || timer_ticks() >= owner_skip_until)) {
            need_resched = 1;                  /* the tracer is waiting for the CPU */
        }
    }
    if (p != idle_proc && p->state == P_RUNNABLE &&
        !(__builtin_expect(trace_pace, 0) && p == trace_pace_owner) && pol->tick(p)) {
        need_resched = 1;
        pol_preempt = 1;
    }
    if (next_deadline_ns != ~0ULL) {
        uint64_t now = timer_ns();
        if (now >= next_deadline_ns) wake_timeouts(now);
    }
    if (__builtin_expect(trace_on, 0)) trace_sched_tick();    /* priority changes */
    for (int i = 0; i < ntick_hooks; i++) tick_hooks[i]();
}

int sched_tick_hook_register(void (*fn)(void)) {
    uint64_t f = irq_save();
    int r = -1;
    if (ntick_hooks < 8) { tick_hooks[ntick_hooks++] = fn; r = 0; }
    irq_restore(f);
    return r;
}

/* ---- sleeping and waking ----------------------------------------------------------- */

static void wq_unlink(struct wait_queue *wq, struct proc *p) {
    struct proc **pp = &wq->head, *prev = NULL;
    while (*pp && *pp != p) { prev = *pp; pp = &(*pp)->wq_next; }
    if (!*pp) return;
    *pp = p->wq_next;
    if (wq->tail == p) wq->tail = prev;
    p->wq_next = NULL;
}

/* The one sleep primitive. wq may be NULL (pure timeout); deadline_ns 0 = none. */
int sleep_until(struct wait_queue *wq, int intr, uint64_t deadline_ns) {
    uint64_t f = irq_save();
    struct proc *p = cur_proc;
    if (!p || p == idle_proc) {
        /* Before the scheduler runs (or misuse from idle): wait for any interrupt. */
        __asm__ volatile("sti; hlt; cli" ::: "memory");
        int r = (deadline_ns && timer_ns() >= deadline_ns) ? -ETIMEDOUT : 0;
        irq_restore(f);
        return r;
    }
    if (intr && (intr == WQ_KILLABLE ? signal_fatal_pending() : signal_pending())) {
        irq_restore(f);
        return -EINTR;
    }
    if (deadline_ns && timer_ns() >= deadline_ns) { irq_restore(f); return -ETIMEDOUT; }
    p->state = P_SLEEPING;
    p->sleep_intr = intr;
    p->timed_out = 0;
    p->wq = wq;
    p->wq_next = NULL;
    if (wq) {
        if (wq->tail) wq->tail->wq_next = p; else wq->head = p;
        wq->tail = p;
    }
    p->wake_at_ns = deadline_ns;
    if (deadline_ns && deadline_ns < next_deadline_ns) next_deadline_ns = deadline_ns;
    if (!(__builtin_expect(trace_pace, 0) && p == trace_pace_owner)) pol->blocked(p);
    if (__builtin_expect(trace_on, 0)) trace_sched_stop(p, K36TR_STOP_BLOCK);
    sched_switch();
    /* Woken: by wq_wake_*, a timeout, or a signal (which leaves us on the queue). */
    if (p->wq) { wq_unlink(p->wq, p); p->wq = NULL; }
    p->wake_at_ns = 0;
    int r = 0;
    if (p->timed_out) r = -ETIMEDOUT;
    else if (intr && (intr == WQ_KILLABLE ? signal_fatal_pending() : signal_pending())) r = -EINTR;
    irq_restore(f);
    return r;
}

/* Wake a sleeping process for any reason (used by signals). irq-safe. */
void proc_wake_sleeper(struct proc *p) {
    uint64_t f = irq_save();
    if (p->state == P_SLEEPING) {
        if (p->wq) { wq_unlink(p->wq, p); p->wq = NULL; }
        if (__builtin_expect(trace_on, 0)) p->tr_wake_sig = 1;
        sched_make_runnable(p);
    }
    irq_restore(f);
}

int wq_sleep(struct wait_queue *wq, int interruptible) {
    return sleep_until(wq, interruptible, 0);
}

int wq_sleep_timeout(struct wait_queue *wq, int interruptible, uint64_t timeout_ms) {
    return sleep_until(wq, interruptible, timer_ns() + timeout_ms * 1000000ULL);
}

void wq_wake_one(struct wait_queue *wq) {
    uint64_t f = irq_save();
    struct proc *p = wq->head;
    if (p) {
        wq->head = p->wq_next;
        if (!wq->head) wq->tail = NULL;
        p->wq_next = NULL;
        p->wq = NULL;
        sched_make_runnable(p);
    }
    irq_restore(f);
}

/* Wake one particular sleeper of wq (futexes wake only the threads waiting on one word;
 * see kernel/proc/thread.c). irq-safe. */
void wq_wake_this(struct wait_queue *wq, struct proc *p) {
    uint64_t f = irq_save();
    if (p->state == P_SLEEPING && p->wq == wq) {
        wq_unlink(wq, p);
        p->wq = NULL;
        sched_make_runnable(p);
    }
    irq_restore(f);
}

/* Move a sleeper from one queue to the tail of another without waking it (FUTEX_REQUEUE). */
void wq_move(struct wait_queue *from, struct wait_queue *to, struct proc *p) {
    uint64_t f = irq_save();
    if (p->state == P_SLEEPING && p->wq == from) {
        wq_unlink(from, p);
        p->wq_next = NULL;
        if (to->tail) to->tail->wq_next = p; else to->head = p;
        to->tail = p;
        p->wq = to;
    }
    irq_restore(f);
}

void wq_wake_all(struct wait_queue *wq) {
    uint64_t f = irq_save();
    while (wq->head) wq_wake_one(wq);
    irq_restore(f);
}

void sched_yield_cpu(void) {
    if (!cur_proc) return;
    uint64_t f = irq_save();
    struct proc *p = cur_proc;
    if (__builtin_expect(trace_pace, 0) && p == trace_pace_owner) {
        owner_ready = 1;
    } else if (p != idle_proc) {
        if (__builtin_expect(trace_on, 0)) trace_sched_stop(p, K36TR_STOP_YIELD);
        note_ready(p);
        pol->yielded(p);
    }
    sched_switch();
    irq_restore(f);
}

void sched_sleep_ms(uint64_t ms) {
    if (!cur_proc) { timer_sleep_ms(ms); return; }
    uint64_t deadline = timer_ns() + ms * 1000000ULL;
    while (sleep_until(NULL, 0, deadline) != -ETIMEDOUT) ;
}

/* ---- mutexes and condition variables ----------------------------------------------- */

/* Tracing (docs/observe-iosync.md): each primitive tells the tracer what happened behind one
 * flag test; the hooks (kernel/trace/trace_iosync.c) record who took, waited for, released
 * a lock, and who slept on / woke a condition variable. The code lab 6 asks for only CALLS
 * these functions, so the events are the same for the reference and the student's code. */
void mutex_lock(struct mutex *m) {
    uint64_t f = irq_save();
    uint64_t t0 = 0;
    if (m->locked && __builtin_expect(trace_on, 0)) t0 = trace_lock_wait(m);
    while (m->locked) {
        if (__builtin_expect(trace_on, 0))
            trace_wait_hint(K36TR_WAIT_LOCK, m->owner ? (long)proc_pid(m->owner) : 0);
        wq_sleep(&m->wq, 0);
    }
    m->locked = 1;
    m->owner = cur_proc;
    if (__builtin_expect(trace_on, 0)) trace_lock_acquired(m, t0);
    irq_restore(f);
}

int mutex_trylock(struct mutex *m) {
    uint64_t f = irq_save();
    int ok = !m->locked;
    if (ok) {
        m->locked = 1;
        m->owner = cur_proc;
        if (__builtin_expect(trace_on, 0)) trace_lock_acquired(m, 0);
    }
    irq_restore(f);
    return ok;
}

void mutex_unlock(struct mutex *m) {
    uint64_t f = irq_save();
    if (__builtin_expect(trace_on, 0)) trace_lock_release(m);
    m->locked = 0;
    m->owner = NULL;
    wq_wake_one(&m->wq);
    irq_restore(f);
}

/* Interrupts stay disabled from the unlock until we are on the queue, and kernel code is
 * not preempted, so a cv_signal cannot slip in between (no lost wake-up). */
void cv_wait(struct condvar *cv, struct mutex *m) {
    uint64_t f = irq_save();
    uint64_t t0 = 0;
    if (__builtin_expect(trace_on, 0)) t0 = trace_cv_wait(cv, m);
    mutex_unlock(m);
    if (__builtin_expect(trace_on, 0)) trace_wait_hint(K36TR_WAIT_CONDVAR, 0);
    wq_sleep(&cv->wq, 0);
    if (__builtin_expect(trace_on, 0)) trace_cv_woke(cv, m, t0, 0);
    irq_restore(f);
    mutex_lock(m);
}

int cv_wait_intr(struct condvar *cv, struct mutex *m) {
    uint64_t f = irq_save();
    uint64_t t0 = 0;
    if (__builtin_expect(trace_on, 0)) t0 = trace_cv_wait(cv, m);
    mutex_unlock(m);
    if (__builtin_expect(trace_on, 0)) trace_wait_hint(K36TR_WAIT_CONDVAR, 0);
    int r = wq_sleep(&cv->wq, 1);
    if (__builtin_expect(trace_on, 0)) trace_cv_woke(cv, m, t0, r);
    irq_restore(f);
    mutex_lock(m);
    return r;
}

void cv_signal(struct condvar *cv) {
    if (__builtin_expect(trace_on, 0)) trace_cv_signal(cv, 0);
    wq_wake_one(&cv->wq);
}
void cv_broadcast(struct condvar *cv) {
    if (__builtin_expect(trace_on, 0)) trace_cv_signal(cv, 1);
    wq_wake_all(&cv->wq);
}

/* ---- kernel threads ------------------------------------------------------------------ */

int kthread_create(const char *name, void (*fn)(void *arg), void *arg, unsigned flags) {
    struct proc *p = proc_alloc(1);
    if (!p) return -EAGAIN;
    strlcpy(p->name, name ? name : "kthread", sizeof p->name);
    p->kflags = flags;
    p->io = io_proc_create_kthread();
    p->ppid = 0;
    fpu_init_state(p->fpu);
    /* Initial stack for switch_context: 6 callee-saved registers (R12 = fn, R13 = arg),
     * then the return address kthread_trampoline at an address = 8 (mod 16), so the
     * trampoline starts with the stack aligned as after a `call`. */
    uint64_t *sp = (uint64_t *)(p->kstack_top - 16);
    *--sp = (uint64_t)kthread_trampoline;
    *--sp = 0;                  /* rbp */
    *--sp = 0;                  /* rbx */
    *--sp = (uint64_t)fn;       /* r12 */
    *--sp = (uint64_t)arg;      /* r13 */
    *--sp = 0;                  /* r14 */
    *--sp = 0;                  /* r15 */
    p->ctx_rsp = (uint64_t)sp;
    int pid = p->pid;
    sched_make_runnable(p);
    return pid;
}

void kthread_exit(void) __attribute__((noreturn));
void kthread_exit(void) {
    struct proc *p = cur_proc;
    io_proc_exit(p->io);
    p->io = NULL;
    irq_disable();
    p->state = P_DEAD;              /* freed by sched_finish_switch of whoever runs next */
    sched_block_exit();
}
