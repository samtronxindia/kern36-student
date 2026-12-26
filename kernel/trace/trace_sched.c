/* Scheduling and process events (kinds 16-31, user/include/k36_trace.h): which process
 * becomes ready and why, which one the policy picks (and who else was waiting), why a
 * process stops running, priority changes, fork, exec, exit, wait, orphans and signals.
 *
 * The hooks are called by the scheduler MECHANISM (kernel/sched/sched.c) and the process
 * core (kernel/proc/), never by a policy: the events are the same under every policy and in
 * the students' tree, and they show WHAT the policy decided, never how. Every call site
 * tests trace_on first (one predictable branch when tracing is off), the hooks never
 * sleep or allocate, and most run with interrupts disabled (inside sched_switch, from
 * the timer interrupt), so a record is built on the stack and appended with trace_emit().
 *
 * "The process the policy has on the CPU" (view_cur) is tracked here so that a SCHED_RUN
 * event is recorded only when the policy really picked somebody else: the tracer itself
 * (the session's owner) is never shown, and a process that only lent the CPU to the tracer
 * (pacing, kernel/sched/sched.c) does not "run again". */
#define K36_TRACE_KERNEL
#include "../../user/include/k36_trace.h"
#include <kernel/file.h>
#include <kernel/proc_internal.h>
#include <kernel/string.h>
#include <kernel/timer.h>
#include <kernel/trace.h>
#include <stddef.h>
#include "trace_internal.h"

_Static_assert(sizeof(((struct k36_trace_event *)0)->u.run) == 88, "u.run must be 88 bytes");
_Static_assert(sizeof(((struct k36_trace_event *)0)->u.ready) <= 88, "u.ready");
_Static_assert(sizeof(((struct k36_trace_event *)0)->u.stop) <= 88, "u.stop");
_Static_assert(sizeof(((struct k36_trace_event *)0)->u.prio) <= 88, "u.prio");
_Static_assert(sizeof(((struct k36_trace_event *)0)->u.hold) <= 88, "u.hold");
_Static_assert(sizeof(((struct k36_trace_event *)0)->u.release) <= 88, "u.release");
_Static_assert(sizeof(((struct k36_trace_event *)0)->u.fork) <= 88, "u.fork");
_Static_assert(sizeof(((struct k36_trace_event *)0)->u.exec) == 88, "u.exec must be 88 bytes");
_Static_assert(sizeof(((struct k36_trace_event *)0)->u.pexit) <= 88, "u.pexit");
_Static_assert(sizeof(((struct k36_trace_event *)0)->u.reap) <= 88, "u.reap");
_Static_assert(sizeof(((struct k36_trace_event *)0)->u.orphan) <= 88, "u.orphan");
_Static_assert(sizeof(((struct k36_trace_event *)0)->u.sig) <= 88, "u.sig");
_Static_assert(sizeof(((struct k36_trace_event *)0)->u.sigact) <= 88, "u.sigact");
_Static_assert(sizeof(struct k36_trace_pace) == 24, "struct k36_trace_pace layout");
_Static_assert(sizeof(struct k36_trace_pace_status) == 64, "struct k36_trace_pace_status layout");
_Static_assert(sizeof(struct k36_trace_event) == 128, "struct k36_trace_event must be 128 bytes");

static struct proc *view_cur;        /* the process the policy last put on the CPU (or idle);
                                      * NULL once it stopped running */
static int view_prev_pid;            /* the last one that stopped */
static int view_prev_traced;

static uint64_t since(uint64_t t, uint64_t now) {
    return t && t >= trace_start_ns() && now > t ? now - t : 0;
}

static int level_of(struct proc *p) {
    const struct sched_policy *pol = sched_current_policy();
    if (!p || p == sched_idle() || !pol->priority) return 0;
    int l = pol->priority(p);
    return l < 0 ? 0 : l > 255 ? 255 : l;
}

static int skip_ready(const struct proc *q, const struct proc *x1, const struct proc *x2) {
    return !q || q->state != P_RUNNABLE || q == x1 || q == x2 || q == sched_idle() ||
           q == trace_owner() || q == sched_pace_parked() || q->pace_deferred;
}

/* The processes waiting for the CPU (runnable, not running, not the tracer), highest
 * priority first, then in the order they joined the ready queue: up to max of them into
 * pids/levels. Returns how many there are in all. IF=0. */
static int ready_list(const struct proc *x1, const struct proc *x2, int32_t *pids,
                      uint8_t *levels, int max, uint8_t *nlisted) {
    struct proc *best[K36TR_READY_LIST];
    int lv[K36TR_READY_LIST];
    int n = 0, total = 0;
    if (max > K36TR_READY_LIST) max = K36TR_READY_LIST;
    for (int i = 0; i < NPROC; i++) {
        struct proc *q = proc_table[i];
        if (skip_ready(q, x1, x2)) continue;
        total++;
        if (!max) continue;
        int l = level_of(q);
        if (n == max && (lv[n - 1] < l || (lv[n - 1] == l && best[n - 1]->ready_seq <= q->ready_seq)))
            continue;                          /* not among the first `max` */
        int k = n < max ? n++ : max - 1;       /* insertion sort, by (level, ready_seq) */
        while (k > 0 && (lv[k - 1] > l || (lv[k - 1] == l && best[k - 1]->ready_seq > q->ready_seq))) {
            best[k] = best[k - 1];
            lv[k] = lv[k - 1];
            k--;
        }
        best[k] = q;
        lv[k] = l;
    }
    for (int k = 0; k < n; k++) {
        pids[k] = best[k]->pid;
        if (levels) levels[k] = (uint8_t)lv[k];
    }
    if (nlisted) *nlisted = (uint8_t)n;
    return total;
}

static int count_ready(const struct proc *x1, const struct proc *x2) {
    return ready_list(x1, x2, NULL, NULL, 0, NULL);
}

static void copy_policy(char out[8]) {
    strncpy(out, sched_current_policy()->name, 8);
}

void trace_sched_session_start(void) {
    view_cur = NULL;
    view_prev_pid = 0;
    view_prev_traced = 0;
    for (int i = 0; i < NPROC; i++) {
        struct proc *q = proc_table[i];
        if (q) { q->tr_level = (int16_t)level_of(q); q->tr_ran = 1; }   /* FIRST: only new ones */
    }
}

/* ---- scheduling ----------------------------------------------------------------------- */

void trace_sched_ready(struct proc *p, int why) {
    uint64_t now = trace_sched_clock();
    if (p->tr_wake_sig && why == K36TR_READY_WOKEN) why = K36TR_READY_SIGNAL;
    p->tr_wake_sig = 0;
    uint64_t slept = why == K36TR_READY_NEW ? 0 : since(p->tr_block_ns, now);
    p->tr_ready_ns = now;
    if (why == K36TR_READY_NEW) { p->tr_wait = 0; p->tr_wait_arg = 0; }
    if (!trace_wants(K36TR_M_SCHED) || !trace_is_traced(p)) return;
    struct k36_trace_event e;
    trace_fill_header(&e, K36TR_EV_SCHED_READY, p, 0);
    e.u.ready.why = why;
    struct proc *c = cur_proc;
    if (trace_cur_irq) {
        e.u.ready.waker_irq = trace_cur_irq;
    } else if (c && c != p && c != sched_idle()) {
        e.u.ready.waker_pid = c->pid;
        strlcpy(e.u.ready.waker_comm, c->name, sizeof e.u.ready.waker_comm);
    }
    e.u.ready.waited = why == K36TR_READY_NEW ? 0 : p->tr_wait;
    e.u.ready.wait_arg = why == K36TR_READY_NEW ? 0 : p->tr_wait_arg;
    e.u.ready.level = (uint8_t)level_of(p);
    e.u.ready.slept_ns = slept;
    e.u.ready.nready = count_ready(c, NULL) + (p->pace_deferred ? 1 : 0);
    e.u.ready.cpu_pid = c ? c->pid : 0;
    trace_emit(&e);
}

void trace_sched_run(struct proc *prev, struct proc *next, int from_policy) {
    (void)prev;
    if (!from_policy || !next || next == trace_owner() || next == view_cur) return;
    struct proc *before = view_cur;
    int prev_pid = before ? before->pid : view_prev_pid;
    int prev_traced = before ? trace_is_traced(before) : view_prev_traced;
    view_cur = next;
    uint64_t now = trace_sched_clock();
    int first = !next->tr_ran;
    next->tr_ran = 1;
    uint64_t waited = next == sched_idle() ? 0 : since(next->tr_ready_ns, now);
    next->tr_run_ns = now;
    if (!trace_wants(K36TR_M_SCHED) || (!trace_is_traced(next) && !prev_traced)) return;
    struct k36_trace_event e;
    trace_fill_header(&e, K36TR_EV_SCHED_RUN, next, 0);
    e.u.run.wait_ns = waited;
    e.u.run.prev_pid = prev_pid;
    copy_policy(e.u.run.policy);
    e.u.run.level = (uint8_t)level_of(next);
    e.u.run.flags = first && next != sched_idle() ? K36TR_RUNF_FIRST : 0;
    e.u.run.nready = ready_list(next, NULL, e.u.run.ready, e.u.run.ready_level, K36TR_READY_LIST,
                                &e.u.run.nlisted);
    trace_emit(&e);
}

static int is_read_call(int nr) {
    return nr == 0 || nr == 17 || nr == 19 || nr == 45 || nr == 47 || nr == 43;
}

static int is_rw_call(int nr) {
    return is_read_call(nr) || nr == 1 || nr == 18 || nr == 20 || nr == 44 || nr == 46;
}

/* What is p (the current process, about to sleep) waiting for? IF=0. */
static void classify(struct proc *p, int32_t *nr_out, char *obj, size_t objcap) {
    uint64_t now = timer_ns();             /* wake_at_ns is on the wall clock */
    int nr = -1;
    struct interrupt_frame *f = p->kthread ? NULL : proc_uframe(p);
    if (f && f->vector == SYSCALL_VECTOR) nr = (int)f->rax;
    *nr_out = nr;
    obj[0] = 0;
    /* A hint says what the kernel code waits on; a condition variable inside read() or
     * write() of a pipe or terminal is better told as "data in a pipe" (below). */
    if (p->tr_hint && !(p->tr_hint - 1 == K36TR_WAIT_CONDVAR && f && is_rw_call(nr))) {
        p->tr_wait = (uint8_t)(p->tr_hint - 1);
        p->tr_wait_arg = p->tr_hint_arg;
        p->tr_hint = 0;
        return;
    }
    int hint = p->tr_hint ? p->tr_hint - 1 : -1;
    p->tr_hint = 0;
    p->tr_wait_arg = 0;
    if ((!p->wq || nr == 230) && p->wake_at_ns) {     /* 230: clock_nanosleep (sys_time.c) */
        p->tr_wait = K36TR_WAIT_SLEEP;
        p->tr_wait_arg = p->wake_at_ns > now ? (int64_t)((p->wake_at_ns - now + 999999) / 1000000) : 0;
        return;
    }
    if (p->wq == &p->child_wq) {
        p->tr_wait = K36TR_WAIT_CHILD;
        p->tr_wait_arg = nr == 61 && f ? (int64_t)(int32_t)f->rdi : -1;
        return;
    }
    p->tr_wait = K36TR_WAIT_OTHER;
    if (!f) return;
    if (is_rw_call(nr)) {
        int fd = (int)f->rdi;
        p->tr_wait_arg = fd;
        struct file *fl = fd_get(fd);         /* a reference for a moment: no release */
        if (!fl) return;
        const char *name = fl->ops && fl->ops->name ? fl->ops->name : "";
        strlcpy(obj, name, objcap);
        file_put(fl);
        if (!strncmp(name, "pipe", 4))
            p->tr_wait = is_read_call(nr) ? K36TR_WAIT_PIPE_READ : K36TR_WAIT_PIPE_WRITE;
        else if (!strcmp(name, "tty"))
            p->tr_wait = K36TR_WAIT_TTY;
        else if (!strcmp(name, "socket"))
            p->tr_wait = K36TR_WAIT_SOCKET;
        else if (hint >= 0)
            p->tr_wait = (uint8_t)hint;
        return;
    }
    switch (nr) {
    case 7: case 23: case 232: case 270: case 271: case 281:
        p->tr_wait = K36TR_WAIT_POLL; break;          /* poll, select, epoll_wait, pselect, ppoll */
    case 34: case 130:
        p->tr_wait = K36TR_WAIT_SIGNAL; break;        /* pause, rt_sigsuspend */
    case 1301:
        p->tr_wait = K36TR_WAIT_TRACE; break;         /* k36_trace_read */
    case 35: case 230:
        p->tr_wait = K36TR_WAIT_SLEEP; break;         /* nanosleep, clock_nanosleep */
    }
}

void trace_wait_hint(int what, long arg) {
    struct proc *p = cur_proc;
    if (!p) return;
    p->tr_hint = (uint8_t)(what + 1);
    p->tr_hint_arg = arg;
}

void trace_sched_stop(struct proc *p, int why) {
    uint64_t now = trace_sched_clock();
    if (p == view_cur) {
        view_cur = NULL;
        view_prev_pid = p->pid;
        view_prev_traced = trace_is_traced(p);
    }
    int32_t nr = -1;
    char obj[12] = "";
    if (why == K36TR_STOP_BLOCK) {
        classify(p, &nr, obj, sizeof obj);
        p->tr_block_ns = now;
    } else if (why == K36TR_STOP_PREEMPT || why == K36TR_STOP_YIELD) {
        p->tr_ready_ns = now;
    } else if (why == K36TR_STOP_EXIT && !p->tr_exit_ns) {
        p->tr_exit_ns = now;
    }
    if (!trace_wants(K36TR_M_SCHED) || !trace_is_traced(p)) return;
    struct k36_trace_event e;
    trace_fill_header(&e, K36TR_EV_SCHED_STOP, p, 0);
    e.u.stop.why = why;
    e.u.stop.ran_ns = since(p->tr_run_ns, now);
    e.u.stop.cpu_ms = p->cpu_ticks * 1000 / TIMER_HZ;
    e.u.stop.syscall_nr = nr;
    e.u.stop.level = (uint8_t)level_of(p);
    if (why == K36TR_STOP_BLOCK) {
        e.u.stop.waited = p->tr_wait;
        e.u.stop.wait_arg = p->tr_wait_arg;
        e.u.stop.wake_at_ns = p->wake_at_ns;
        memcpy(e.u.stop.object, obj, sizeof e.u.stop.object);
    }
    if (why == K36TR_STOP_EXIT) e.u.stop.status = p->exit_status;
    if (why == K36TR_STOP_PREEMPT) {
        int me = level_of(p);
        for (int i = 0; i < NPROC; i++) {
            struct proc *q = proc_table[i];
            if (!skip_ready(q, p, NULL) && level_of(q) < me) { e.u.stop.flags |= K36TR_STOPF_HIGHER; break; }
        }
    }
    e.u.stop.nready = count_ready(p, NULL);
    trace_emit(&e);
}

/* Timer tick (interrupt context): report priority changes. Only policies with levels
 * have any; the three round-robin/FIFO policies are skipped without a scan. */
void trace_sched_tick(void) {
    const struct sched_policy *pol = sched_current_policy();
    if (!trace_wants(K36TR_M_SCHED) || trace_held || pol == &sched_policy_default ||
        pol == &sched_policy_rr || pol == &sched_policy_fifo)
        return;
    for (int i = 0; i < NPROC; i++) {
        struct proc *q = proc_table[i];
        if (!q || q == sched_idle() || (q->state != P_RUNNABLE && q->state != P_SLEEPING)) continue;
        int l = level_of(q);
        if (l == q->tr_level) continue;
        int old = q->tr_level;
        q->tr_level = (int16_t)l;
        if (!trace_is_traced(q)) continue;
        struct k36_trace_event e;
        trace_fill_header(&e, K36TR_EV_SCHED_PRIO, q, 0);
        e.u.prio.old_level = old;
        e.u.prio.new_level = l;
        e.u.prio.why = l > old ? K36TR_PRIO_DEMOTE : l == 0 ? K36TR_PRIO_BOOST : K36TR_PRIO_OTHER;
        e.u.prio.running = q == cur_proc;
        e.u.prio.cpu_ms = q->cpu_ticks * 1000 / TIMER_HZ;
        copy_policy(e.u.prio.policy);
        trace_emit(&e);
    }
}

/* ---- processes -------------------------------------------------------------------------- */

static int proc_wanted(const struct proc *a, const struct proc *b) {
    return trace_wants(K36TR_M_PROC) && (trace_is_traced(a) || (b && trace_is_traced(b)));
}

void trace_proc_fork_event(struct proc *parent, struct proc *child) {
    child->tr_level = 0;
    if (!proc_wanted(parent, child)) return;
    int n = 0;
    for (int i = 0; i < NPROC; i++) {
        struct proc *q = proc_table[i];
        if (q && q->parent == parent && q == q->leader && q->state != P_DEAD) n++;
    }
    struct k36_trace_event e;
    trace_fill_header(&e, K36TR_EV_PROC_FORK, parent, 0);
    e.u.fork.child_pid = child->pid;
    e.u.fork.nchildren = n;
    e.u.fork.ppid = parent->ppid;
    trace_emit(&e);
}

void trace_proc_exec(struct proc *p, const char *path) {
    if (!proc_wanted(p, NULL)) return;
    struct k36_trace_event e;
    trace_fill_header(&e, K36TR_EV_PROC_EXEC, p, 0);
    const char *base = path;
    for (const char *c = path; *c; c++) if (*c == '/' && c[1]) base = c + 1;
    strlcpy(e.comm, base, sizeof e.comm);
    strlcpy(e.u.exec.old_comm, p->name, sizeof e.u.exec.old_comm);
    if (strlcpy(e.u.exec.path, path, sizeof e.u.exec.path) >= sizeof e.u.exec.path)
        e.u.exec.flags = K36TR_F_TRUNC;
    trace_emit(&e);
}

void trace_proc_exit_event(struct proc *p, int status) {
    uint64_t now = trace_sched_clock();
    p->tr_exit_ns = now;
    if (!proc_wanted(p, NULL)) return;
    struct k36_trace_event e;
    trace_fill_header(&e, K36TR_EV_PROC_EXIT, p, 0);
    struct proc *par = p->parent;
    e.u.pexit.status = status;
    e.u.pexit.ppid = par ? par->pid : 0;
    if (par) {
        strlcpy(e.u.pexit.parent_comm, par->name, sizeof e.u.pexit.parent_comm);
        e.u.pexit.autoreap = par->sigact[SIGCHLD].handler == SIG_IGN ||
                             (par->sigact[SIGCHLD].flags & 0x2 /* SA_NOCLDWAIT */);
    }
    for (int i = 0; i < NPROC; i++) {
        struct proc *q = proc_table[i];
        if (q && q->parent == p && q == q->leader && q->state != P_DEAD) e.u.pexit.norphans++;
    }
    e.u.pexit.cpu_ms = (p->cpu_ticks + p->dead_ticks) * 1000 / TIMER_HZ;
    uint64_t now_ms = timer_ticks() * 1000 / TIMER_HZ;
    e.u.pexit.lifetime_ns = now_ms > p->start_ms ? (now_ms - p->start_ms) * 1000000ULL : 0;
    trace_emit(&e);
}

void trace_proc_orphan(struct proc *child, struct proc *old_parent) {
    if (!proc_wanted(child, old_parent)) return;
    struct k36_trace_event e;
    trace_fill_header(&e, K36TR_EV_PROC_ORPHAN, child, 0);
    e.u.orphan.old_ppid = old_parent->pid;
    struct proc *init = proc_by_pid(1);
    e.u.orphan.new_ppid = init ? 1 : 0;
    e.u.orphan.zombie = child->state == P_ZOMBIE;
    strlcpy(e.u.orphan.old_parent_comm, old_parent->name, sizeof e.u.orphan.old_parent_comm);
    trace_emit(&e);
}

void trace_proc_reap(struct proc *parent, struct proc *z) {
    if (!proc_wanted(parent, z)) return;
    struct k36_trace_event e;
    trace_fill_header(&e, K36TR_EV_PROC_REAP, parent, 0);
    e.u.reap.child_pid = z->pid;
    e.u.reap.status = z->exit_status;
    e.u.reap.zombie_ns = since(z->tr_exit_ns, trace_sched_clock());
    strlcpy(e.u.reap.child_comm, z->name, sizeof e.u.reap.child_comm);
    trace_emit(&e);
}

void trace_proc_signal(struct proc *target, int sig, int sender, int result, int fault) {
    struct proc *sp = sender > 0 ? proc_by_pid(sender) : NULL;
    if (!proc_wanted(target, sp)) return;
    struct k36_trace_event e;
    trace_fill_header(&e, K36TR_EV_PROC_SIGNAL, target, 0);
    e.u.sig.sig = sig;
    e.u.sig.sender_pid = sender;
    e.u.sig.result = result;
    e.u.sig.fault = fault;
    if (sp) strlcpy(e.u.sig.sender_comm, sp->name, sizeof e.u.sig.sender_comm);
    trace_emit(&e);
}

void trace_proc_sigact(struct proc *p, int sig, int action, uint64_t handler) {
    if (!proc_wanted(p, NULL)) return;
    struct k36_trace_event e;
    trace_fill_header(&e, K36TR_EV_PROC_SIGACT, p, 0);
    e.u.sigact.sig = sig;
    e.u.sigact.action = action;
    e.u.sigact.handler = handler;
    e.u.sigact.sender_pid = sig > 0 && sig <= NSIG ? p->sig_sender[sig] : 0;
    trace_emit(&e);
}

/* ---- threads (kernel/proc/thread.c, proc.c) ---------------------------------------------- */

/* clone(CLONE_THREAD) made thread t of creator's process (t not yet runnable). */
void trace_thread_create(struct proc *creator, struct proc *t) {
    t->tr_level = 0;
    if (!proc_wanted(creator, t)) return;
    struct k36_trace_event e;
    trace_fill_header(&e, K36TR_EV_PROC_THREAD, t, 0);
    e.u.thread.op = K36TR_THR_CREATE;
    e.u.thread.tgid = t->tgid;
    e.u.thread.creator = creator->pid;
    e.u.thread.nthreads = t->leader->nthreads;
    e.u.thread.start = proc_uframe(t)->rsp;
    trace_emit(&e);
}

/* Thread p ends, and others of its process go on (the last one is a PROC_EXIT). */
void trace_thread_exit(struct proc *p, int status) {
    if (!proc_wanted(p, NULL)) return;
    struct k36_trace_event e;
    trace_fill_header(&e, K36TR_EV_PROC_THREAD, p, 0);
    e.u.thread.op = K36TR_THR_EXIT;
    e.u.thread.tgid = p->tgid;
    e.u.thread.nthreads = p->leader->nthreads;
    e.u.thread.status = status;
    trace_emit(&e);
}
