/* Kernel event tracing: watch the CPU enter and leave ring 0.
 *
 * A user program runs at CPL 3 (ring 3). Three things make the CPU itself switch to CPL 0
 * and jump into the kernel: the `syscall` instruction (to the address in the LSTAR MSR,
 * syscall_entry in kernel/arch/x86_64/uentry.S), a hardware interrupt and a CPU exception
 * (both through the IDT, to isr_stub_table in isr.S). Both entry paths build a struct
 * interrupt_frame and call C: syscall_c() and interrupt_dispatch(). Those two functions
 * call the hooks below, so every entry into the kernel and every end of a handler can be
 * recorded. kern36 goes back to ring 3 with IRETQ in both cases (ret_to_user in
 * uentry.S). The scheduler and the process core add context switches and exits.
 *
 * Records go into a fixed ring buffer of fixed-size records (struct k36_trace_event,
 * user/include/k36_trace.h). Recording happens in interrupt context too, so the buffer is
 * protected the way <kernel/proc.h> prescribes for data shared with interrupt handlers:
 * irq_save()/irq_restore() around the few instructions that claim a slot and fill it
 * (one CPU: nothing else can run while interrupts are off). A full buffer never blocks
 * anybody: the event is counted in `dropped` and its sequence number is skipped.
 *
 * The reader (strace, ktrace) sleeps in k36_trace_read. Recording never wakes it
 * directly - an event can be recorded in the middle of sched_switch, where waking a
 * process is not allowed - so a timer-tick hook does it: when the buffer is a quarter
 * full, or 20 ms after the reader went to sleep if anything is waiting. Process exit and
 * the end of the session wake it at once (both in process context).
 *
 * Pacing (slow motion and single steps, section "pacing" below and docs/tracing.md
 * section 12) is also here: emit() notices a paced event and holds the system; the
 * scheduler (kernel/sched/sched.c) does the holding at safe points. The scheduling and
 * process events (kinds 16-31) are built in trace_sched.c. */
#define K36_TRACE_KERNEL
#include "../../user/include/k36_trace.h"
#include <kernel/core.h>
#include <kernel/io.h>
#include <kernel/kerrno.h>
#include <kernel/proc_internal.h>
#include <kernel/string.h>
#include <kernel/timer.h>
#include <kernel/trace.h>
#include <kernel/uaccess.h>
#include <stddef.h>
#include "trace_internal.h"

#ifndef EBUSY
#define EBUSY 16
#endif

_Static_assert(sizeof(struct k36_trace_event) == 128, "struct k36_trace_event must be 128 bytes");
_Static_assert(offsetof(struct k36_trace_event, u) == 40, "event header must be 40 bytes");
_Static_assert(offsetof(struct k36_trace_event, u.sys.data) ==
               offsetof(struct k36_trace_event, u.ret.data), "data[] must not move");
_Static_assert(sizeof(struct k36_trace_status) == 56, "struct k36_trace_status layout");
_Static_assert(K36TR_TIMER_VECTOR == VEC_LAPIC_TIMER, "K36TR_TIMER_VECTOR is the LAPIC timer");

#define CAP K36TR_BUFFER_EVENTS
#define WAKE_EVENTS (CAP / 4)        /* wake the reader when this many are waiting */
#define WAKE_TICKS 20                /* ... or after this many ms of sleep */

volatile int trace_on;               /* the one flag the hot paths test */
volatile int trace_pace;             /* pacing is on (kernel/sched/sched.c tests it) */
volatile int trace_held;             /* the system is held */
struct proc *volatile trace_pace_owner;
volatile uint32_t trace_cur_irq;     /* set by interrupt_dispatch while tracing */

static struct k36_trace_event ring[CAP];        /* 512 KiB */
static unsigned head, tail, count;   /* next slot to write / to read; events waiting */
static uint32_t seq;
static uint64_t recorded, dropped;

static struct {
    uint32_t mode, mask, flags;
    uint32_t gen;                    /* processes with trace_gen == gen are traced */
    struct proc *owner;              /* NULL once the session has stopped */
    int owner_pid;                   /* the reader's PROCESS id (tgid): any thread of it may
                                      * drain, also after STOP and after its exec */
    struct cred owner_cred;
    int ever;                        /* a session was started at least once */
    uint64_t start_ns;               /* when START happened */
} s;

/* Pacing (section "pacing" below). */
#define PACE_WATCHDOG_MS 10000       /* default: release a hold if the owner is silent this long */
#define PACE_USER_MAX_MS 120000      /* a session that is not root's holds at most this long */
#define PACE_SLOW_BACKLOG_MS 10000   /* slow-motion delays pile up at most this far ahead */
static struct {
    uint32_t mode, delay_ms, watchdog_ms;
    uint64_t kinds;
    uint32_t hold_id, step_left, held_mode;
    uint64_t hold_start_ns, until_ns, held_total_ns;
    uint64_t hold_start_tick, last_alive;
    uint32_t watchdog_releases;
} pc;
static void pace_event(const struct k36_trace_event *e);

static struct wait_queue readq;
static volatile int reader_waiting;
static uint64_t reader_since;
static int hooked;

/* ---- who is traced ---------------------------------------------------------------- */

static int is_traced(const struct proc *p) {
    if (!p || p == s.owner) return 0;      /* the owner's own events are never recorded */
    if (s.mode == K36TR_MODE_SYSTEM) return 1;
    return p->trace_gen == s.gen;
}

/* May a session with credentials c trace process t? (docs/tracing.md, Permissions) */
static int may_trace(const struct cred *c, const struct proc *t) {
    if (cred_is_root(c)) return 1;
    if (t->kthread) return 0;
    return t->cred.uid == c->euid && t->cred.euid == c->euid && t->cred.suid == c->euid;
}

/* ---- the ring buffer -------------------------------------------------------------- */

static void fill_header(struct k36_trace_event *e, int kind, const struct proc *p, int cpl) {
    memset(e, 0, sizeof *e);
    e->kind = (uint16_t)kind;
    e->cpl = (uint8_t)cpl;
    if (p) {
        e->pid = p->pid;
        e->uid = p->cred.uid;
        strlcpy(e->comm, p->name, sizeof e->comm);
    }
}

/* Append *e (timestamp and sequence number are filled in here). Any context. */
static void emit(struct k36_trace_event *e) {
    uint64_t f = irq_save();
    e->ts_ns = timer_ns();
    if (e->kind == K36TR_EV_SYSCALL_EXIT)  /* the caller left the entry time in dur_ns */
        e->u.ret.dur_ns = e->ts_ns > e->u.ret.dur_ns ? e->ts_ns - e->u.ret.dur_ns : 0;
    e->seq = seq++;
    if (count == CAP) {
        dropped++;
    } else {
        ring[head] = *e;
        head = (head + 1) % CAP;
        count++;
        recorded++;
        if (trace_pace) pace_event(e);
    }
    irq_restore(f);
}

/* For trace_sched.c (trace_internal.h). */
void trace_emit(struct k36_trace_event *e) { emit(e); }
void trace_fill_header(struct k36_trace_event *e, int kind, const struct proc *p, int cpl) {
    fill_header(e, kind, p, cpl);
}
int trace_is_traced(const struct proc *p) { return is_traced(p); }
int trace_wants(uint32_t maskbits) { return trace_on && (s.mask & maskbits) == maskbits; }
struct proc *trace_owner(void) { return s.owner; }
uint64_t trace_start_ns(void) { return s.start_ns; }
int trace_mode_system(void) { return s.mode == K36TR_MODE_SYSTEM; }
/* The scheduler's clock: timer_ns() without the time the system was held, so that the
 * durations in scheduling events (waited, ran, slept, zombie for) do not count holds. */
uint64_t trace_sched_clock(void) {
    uint64_t now = timer_ns(), held = pc.held_total_ns;
    if (trace_held && now > pc.hold_start_ns) held += now - pc.hold_start_ns;
    return now > held ? now - held : 0;
}

static void pace_release(uint32_t why);

/* Timer interrupt context: wake a sleeping reader when it is worth it (with pacing on, at
 * once: the tracer is outside the policy and should show the event while it is held), and
 * end holds whose time is up. */
static void trace_tick(void) {
    if (trace_held) {
        uint64_t now_ms = timer_ticks() * 1000 / TIMER_HZ;
        if (pc.held_mode == K36TR_PACE_SLOW && timer_ns() >= pc.until_ns)
            pace_release(K36TR_REL_TIMEOUT);
        else if (now_ms - pc.last_alive * 1000 / TIMER_HZ >= pc.watchdog_ms)
            pace_release(K36TR_REL_WATCHDOG);
        else if (!cred_is_root(&s.owner_cred) &&
                 now_ms - pc.hold_start_tick * 1000 / TIMER_HZ >= PACE_USER_MAX_MS)
            pace_release(K36TR_REL_WATCHDOG);
    }
    if (!reader_waiting || !count) return;
    if (trace_pace || count >= WAKE_EVENTS || timer_ticks() - reader_since >= WAKE_TICKS) {
        reader_waiting = 0;
        wq_wake_all(&readq);
    }
}

/* ---- pacing -------------------------------------------------------------------------
 * The owner chooses kinds to pace and a mode (K36TR_PACE): SLOW holds the system for
 * delay_ms after each paced event, STEP holds it until K36TR_CONTINUE. "Held" means
 * trace_held = 1: the scheduler stops the process on the CPU at its next safe point and
 * freezes the policy (kernel/sched/sched.c, "pacing"); need_resched makes the running
 * process reach that safe point at once. Events are recorded in any context, including
 * interrupt handlers and sched_switch, where nothing may sleep: emit() only sets the flag.
 * Everything here runs with interrupts disabled. */

static int pace_kind(int kind) {
    if (kind <= 0 || kind >= 64 || kind == K36TR_EV_PACE_HOLD || kind == K36TR_EV_PACE_RELEASE)
        return 0;
    return pc.kinds ? (int)((pc.kinds >> kind) & 1) : 1;
}

static void pace_hold(uint32_t paced_seq, int kind, uint32_t mode) {
    trace_held = 1;
    pc.hold_id++;
    pc.held_mode = mode;
    pc.hold_start_ns = timer_ns();
    pc.hold_start_tick = timer_ticks();
    pc.until_ns = mode == K36TR_PACE_SLOW ? pc.hold_start_ns + pc.delay_ms * 1000000ULL : 0;
    struct k36_trace_event h;
    fill_header(&h, K36TR_EV_PACE_HOLD, NULL, 0);
    h.u.hold.hold_id = pc.hold_id;
    h.u.hold.mode = mode;
    h.u.hold.paced_seq = paced_seq;
    h.u.hold.paced_kind = (uint16_t)kind;
    h.u.hold.until_ns = pc.until_ns;
    emit(&h);
    need_resched = 1;            /* the process on the CPU: to your safe point */
}

static void pace_event(const struct k36_trace_event *e) {
    if (!pace_kind(e->kind)) return;
    if (pc.mode == K36TR_PACE_SLOW) {
        if (!trace_held) {
            pace_hold(e->seq, e->kind, K36TR_PACE_SLOW);
        } else if (pc.held_mode == K36TR_PACE_SLOW) {   /* each event costs its delay */
            uint64_t limit = timer_ns() + PACE_SLOW_BACKLOG_MS * 1000000ULL;
            if (pc.until_ns < limit) pc.until_ns += pc.delay_ms * 1000000ULL;
        }
    } else if (pc.mode == K36TR_PACE_STEP && !trace_held) {
        if (pc.step_left) pc.step_left--;
        else pace_hold(e->seq, e->kind, K36TR_PACE_STEP);
    }
}

static void pace_release(uint32_t why) {
    uint64_t f = irq_save();
    if (!trace_held) { irq_restore(f); return; }
    trace_held = 0;
    uint64_t held = timer_ns() - pc.hold_start_ns;
    pc.held_total_ns += held;
    if (why == K36TR_REL_WATCHDOG) pc.watchdog_releases++;
    int n = sched_pace_release();
    struct k36_trace_event r;
    fill_header(&r, K36TR_EV_PACE_RELEASE, NULL, 0);
    r.u.release.hold_id = pc.hold_id;
    r.u.release.why = why;
    r.u.release.deferred = (uint32_t)n;
    r.u.release.held_ns = held;
    r.u.release.held_total_ns = pc.held_total_ns;
    if (trace_on) emit(&r);
    irq_restore(f);
}

/* Pacing off: release any hold, the owner goes back under the policy. */
static void pace_off(uint32_t why) {
    uint64_t f = irq_save();
    pace_release(why);
    if (trace_pace) sched_pace_off();
    trace_pace = 0;
    trace_pace_owner = NULL;
    pc.mode = K36TR_PACE_OFF;
    pc.step_left = 0;
    irq_restore(f);
}

static long op_pace(struct proc *me, const struct k36_trace_pace *ucfg) {
    struct k36_trace_pace c;
    if (copy_from_user(&c, ucfg, sizeof c) < 0) return -EFAULT;
    if (c.mode > K36TR_PACE_STEP || c.flags) return -EINVAL;
    if (c.mode == K36TR_PACE_SLOW && (c.delay_ms < 1 || c.delay_ms > 10000)) return -EINVAL;
    if (c.watchdog_ms && (c.watchdog_ms < 100 || c.watchdog_ms > 600000)) return -EINVAL;
    if (c.mode == K36TR_PACE_OFF) { pace_off(K36TR_REL_MODE); return 0; }
    uint64_t f = irq_save();
    if (c.mode != pc.mode) pace_release(K36TR_REL_MODE);
    pc.mode = c.mode;
    pc.delay_ms = c.delay_ms;
    pc.kinds = c.kinds;
    pc.watchdog_ms = c.watchdog_ms ? c.watchdog_ms : PACE_WATCHDOG_MS;
    pc.step_left = 0;
    trace_pace_owner = me;
    trace_pace = 1;
    irq_restore(f);
    return 0;
}

static long op_pace_status(struct k36_trace_pace_status *uout) {
    struct k36_trace_pace_status st;
    memset(&st, 0, sizeof st);
    uint64_t f = irq_save();
    st.mode = pc.mode;
    st.delay_ms = pc.delay_ms;
    st.kinds = pc.kinds;
    st.watchdog_ms = pc.watchdog_ms;
    st.held = trace_held ? 1 : 0;
    st.hold_id = pc.hold_id;
    struct proc *pp = sched_pace_parked();
    st.parked_pid = trace_held && pp ? pp->pid : 0;
    st.deferred = (uint32_t)sched_pace_deferred();
    st.step_left = pc.step_left;
    st.held_total_ns = pc.held_total_ns;
    st.watchdog_releases = pc.watchdog_releases;
    strncpy(st.policy, sched_current_policy()->name, sizeof st.policy);
    irq_restore(f);
    return copy_to_user(uout, &st, sizeof st) < 0 ? -EFAULT : 0;
}

/* ---- what to copy from user memory ------------------------------------------------- */

/* Which argument of system call nr is a C string worth recording at entry (a path, or
 * symlink's target), which is a buffer the kernel READS (write: arg 1, length in arg 2),
 * and which is a buffer the kernel WRITES (read: arg 1, length = the return value).
 * Linux x86_64 numbers. Everything else is recorded as six raw register values. */
enum { CAP_NONE, CAP_STR, CAP_INBUF, CAP_OUTBUF };
struct capture { uint8_t how, arg, lenarg; };

static struct capture capture_rule(long nr) {
    struct capture c = { CAP_NONE, 0, 0 };
    switch (nr) {
    case 2: case 4: case 6: case 21: case 59: case 76: case 80: case 82: case 83: case 84:
    case 85: case 86: case 87: case 88: case 90: case 92: case 94: case 133: case 137:
    case 161: case 165: case 166: case 266:
        c.how = CAP_STR; c.arg = 0; break;           /* open, stat, execve, chdir, ... */
    case 257: case 258: case 259: case 260: case 262: case 263: case 264: case 265:
    case 268: case 269: case 280: case 316: case 322: case 332: case 439:
        c.how = CAP_STR; c.arg = 1; break;           /* openat, newfstatat, unlinkat, ... */
    case 1: case 18: case 44:
        c.how = CAP_INBUF; c.arg = 1; c.lenarg = 2; break;  /* write, pwrite64, sendto */
    case 0: case 17: case 45:
        c.how = CAP_OUTBUF; c.arg = 1; break;        /* read, pread64, recvfrom */
    case 89:
        c.how = CAP_STR; c.arg = 0; break;           /* readlink: path in, buffer out (below) */
    case 267:
        c.how = CAP_STR; c.arg = 1; break;           /* readlinkat */
    case 79:
        c.how = CAP_OUTBUF; c.arg = 0; break;        /* getcwd */
    }
    return c;
}

static int exit_buffer_arg(long nr) {
    if (nr == 89) return 1;          /* readlink(path, buf, size) */
    if (nr == 267) return 2;         /* readlinkat(dirfd, path, buf, size) */
    struct capture c = capture_rule(nr);
    return c.how == CAP_OUTBUF ? c.arg : -1;
}

/* Process context (a system call): copy up to K36TR_DATA_MAX bytes of user memory.
 * copy_from_user may fault pages in; that is what the system call itself is about to do
 * with the same memory anyway. */
static void capture_bytes(struct k36_trace_event *e, int arg, uint64_t uaddr, uint64_t len) {
    e->u.sys.data_arg = (uint8_t)arg;
    if (len > K36TR_DATA_MAX) { len = K36TR_DATA_MAX; e->flags |= K36TR_F_TRUNC; }
    if (len && copy_from_user(e->u.sys.data, (const void *)uaddr, len) < 0) {
        e->flags |= K36TR_F_FAULT;
        return;
    }
    e->u.sys.data_len = (uint8_t)len;
    e->flags |= K36TR_F_DATA;
}

static void capture_string(struct k36_trace_event *e, int arg, uint64_t uaddr) {
    char tmp[K36TR_DATA_MAX + 1];
    e->u.sys.data_arg = (uint8_t)arg;
    long n = strncpy_from_user(tmp, (const char *)uaddr, sizeof tmp);
    if (n == -ENAMETOOLONG) { n = K36TR_DATA_MAX; e->flags |= K36TR_F_TRUNC; }
    if (n < 0) { e->flags |= K36TR_F_FAULT; return; }
    memcpy(e->u.sys.data, tmp, (size_t)n);
    e->u.sys.data_len = (uint8_t)n;
    e->flags |= K36TR_F_DATA;
}

/* ---- hooks: system calls ------------------------------------------------------------ */

int trace_sys_enter(struct interrupt_frame *f, struct trace_sys_state *st) {
    struct proc *p = cur_proc;
    if (!(s.mask & K36TR_M_SYSCALL) || !is_traced(p)) return 0;
    struct k36_trace_event e;
    fill_header(&e, K36TR_EV_SYSCALL_ENTER, p, 3);  /* `syscall` only comes from ring 3 */
    long nr = (long)f->rax;
    uint64_t a[6] = { f->rdi, f->rsi, f->rdx, f->r10, f->r8, f->r9 };
    e.u.sys.nr = (int32_t)nr;
    memcpy(e.u.sys.args, a, sizeof a);
    struct capture c = capture_rule(nr);
    if (c.how == CAP_STR) capture_string(&e, c.arg, a[c.arg]);
    else if (c.how == CAP_INBUF) capture_bytes(&e, c.arg, a[c.arg], a[c.lenarg]);
    st->nr = nr;
    st->exit_arg = exit_buffer_arg(nr);
    st->exit_buf = st->exit_arg >= 0 ? a[st->exit_arg] : 0;
    emit(&e);
    st->t0_ns = e.ts_ns;
    return 1;
}

void trace_sys_exit(struct trace_sys_state *st, long ret) {
    struct proc *p = cur_proc;
    /* Check again: the session may have stopped while the call slept, and a traced
     * process that executed a set-user-ID program is no longer traced (trace_exec). */
    if (!trace_on || !(s.mask & K36TR_M_SYSCALL) || !is_traced(p)) return;
    struct k36_trace_event e;
    fill_header(&e, K36TR_EV_SYSCALL_EXIT, p, 0);
    e.u.ret.nr = (int32_t)st->nr;
    e.u.ret.ret = ret;
    if (st->exit_arg >= 0 && ret > 0) capture_bytes(&e, st->exit_arg, st->exit_buf, (uint64_t)ret);
    e.u.ret.dur_ns = st->t0_ns;      /* emit() turns it into the duration */
    emit(&e);
}

/* ---- hooks: interrupts and exceptions ------------------------------------------------ */

/* An interrupt is recorded for a traced process, and, system-wide, whatever was running:
 * a device does not interrupt on behalf of the process it happens to interrupt, so even
 * interrupts that arrive while the tracer itself runs are shown. Exceptions are caused by
 * the running code: those follow is_traced (the tracer's own page faults are left out). */
static int intr_traced(const struct proc *p, uint64_t v) {
    return is_traced(p) || (v >= 32 && s.mode == K36TR_MODE_SYSTEM);
}

static int intr_wanted(uint64_t v) {
    uint32_t need = v < 32 ? K36TR_M_EXCEPTION : K36TR_M_IRQ;
    if (v == VEC_LAPIC_TIMER) need |= K36TR_M_TIMER;
    return (s.mask & need) == need;
}

/* Interrupts are off (interrupt gate). CR2 is read first, before anything could fault. */
int trace_intr_enter(struct interrupt_frame *f) {
    uint64_t v = f->vector & 0xFF;
    uint64_t cr2 = v == 14 ? read_cr2() : 0;
    struct proc *p = cur_proc;
    if (!intr_wanted(v) || !intr_traced(p, v)) return 0;
    struct k36_trace_event e;
    fill_header(&e, v < 32 ? K36TR_EV_EXCEPTION : K36TR_EV_IRQ, p, (int)(f->cs & 3));
    e.u.intr.vector = (uint32_t)v;
    e.u.intr.error = v < 32 ? f->error_code : 0;
    e.u.intr.rip = f->rip;
    e.u.intr.cr2 = cr2;
    emit(&e);
    return 1;
}

/* The handler returned; the CPU goes back to the CPL in f->cs (after, for ring 3, the
 * return-to-user work: a context switch or a signal handler may come first). */
void trace_intr_exit(struct interrupt_frame *f) {
    uint64_t v = f->vector & 0xFF;
    struct proc *p = cur_proc;
    uint32_t need = K36TR_M_IRET | (v == VEC_LAPIC_TIMER ? K36TR_M_TIMER : 0);
    if (!trace_on || (s.mask & need) != need || !intr_traced(p, v)) return;
    struct k36_trace_event e;
    fill_header(&e, K36TR_EV_IRET, p, 0);
    e.u.intr.vector = (uint32_t)v;
    e.u.intr.rip = f->rip;
    e.u.intr.error = f->cs & 3;      /* the CPL the CPU returns to */
    emit(&e);
}

/* ---- hooks: scheduler and process core -------------------------------------------- */

void trace_switch(struct proc *from, struct proc *to) {
    if (!(s.mask & K36TR_M_CTXSW) || (!is_traced(from) && !is_traced(to))) return;
    if (from == s.owner && to == s.owner) return;
    struct k36_trace_event e;
    fill_header(&e, K36TR_EV_CTXSW, from, 0);
    e.u.sw.to_pid = to ? to->pid : 0;
    e.u.sw.from_state = from->state == P_RUNNABLE ? 'R' : from->state == P_SLEEPING ? 'S' : 'Z';
    if (to) strlcpy(e.u.sw.to_comm, to->name, sizeof e.u.sw.to_comm);
    emit(&e);
}

void trace_fork(struct proc *parent, struct proc *child) {
    if ((s.flags & K36TR_FOLLOW) && s.mode == K36TR_MODE_PROC && parent->trace_gen == s.gen)
        child->trace_gen = s.gen;
    trace_proc_fork_event(parent, child);           /* PROC_FORK (trace_sched.c) */
}

void trace_exec(struct proc *p, const struct cred *nc) {
    if (p->trace_gen != s.gen || cred_is_root(&s.owner_cred)) return;
    if (nc->euid != p->cred.euid || nc->egid != p->cred.egid || nc->suid != p->cred.suid ||
        nc->sgid != p->cred.sgid)
        p->trace_gen = 0;            /* set-user-ID/-group-ID program: stop tracing it */
}

static void session_stop(void) {
    uint64_t f = irq_save();
    pace_off(K36TR_REL_STOP);        /* first: releases a hold while trace_on still records it */
    trace_on = 0;
    s.owner = NULL;
    s.gen++;                         /* every process stops being traced at once */
    irq_restore(f);
    wq_wake_all(&readq);
}

void trace_exit(struct proc *p, int status) {
    trace_proc_exit_event(p, status);               /* PROC_EXIT (trace_sched.c) */
    if ((s.mask & K36TR_M_EXIT) && is_traced(p)) {
        struct k36_trace_event e;
        fill_header(&e, K36TR_EV_EXIT, p, 0);
        e.u.exit.status = status;
        emit(&e);
        wq_wake_all(&readq);
    }
    if (p == s.owner) session_stop();
}

/* A thread that is not the last of its process ends (thread_exit), or the last one ends
 * and is not the leader. The session belongs to the THREAD that started it (s.owner): it
 * ends with it, as it does when a single-threaded owner exits; otherwise s.owner would
 * point at a freed struct proc and no session could ever start again (EBUSY). */
void trace_thread_gone(struct proc *p) {
    if (p == s.owner) session_stop();
}

/* ---- system calls ------------------------------------------------------------------- */

static uint32_t count_traced(void) {
    uint32_t n = 0;
    if (!trace_on || s.mode != K36TR_MODE_PROC) return 0;
    for (int i = 0; i < NPROC; i++) {
        struct proc *q = proc_table[i];
        if (q && q == q->leader && q->state != P_DEAD && q->state != P_UNUSED &&
            !(q->state == P_ZOMBIE && !q->nthreads) && q->trace_gen == s.gen)
            n++;
    }
    return n;
}

/* Tracing a process means tracing all its threads (new ones inherit it at clone). */
static void mark_traced(struct proc *p) {
    struct proc *t;
    p->trace_gen = s.gen;
    for_each_thread(p, t) t->trace_gen = s.gen;
}

/* Gone: every thread of it has ended (a leader whose own thread ended while others run
 * is a ZOMBIE that still counts). */
static int proc_gone(const struct proc *p) {
    return p->state == P_ZOMBIE && !p->leader->nthreads;
}

static long op_start(struct proc *me, const struct k36_trace_config *ucfg) {
    struct k36_trace_config cfg;
    if (copy_from_user(&cfg, ucfg, sizeof cfg) < 0) return -EFAULT;
    if (cfg.mode != K36TR_MODE_PROC && cfg.mode != K36TR_MODE_SYSTEM) return -EINVAL;
    if (cfg.flags & ~K36TR_FOLLOW) return -EINVAL;
    const struct cred *c = &me->cred;
    if (cfg.mode == K36TR_MODE_SYSTEM && !cred_is_root(c)) return -EPERM;
    struct proc *target = NULL;
    if (cfg.pid) {
        target = proc_by_pid(cfg.pid);
        if (!target || proc_gone(target)) return -ESRCH;
        if (!may_trace(c, target) || target == me) return -EPERM;
    }
    if (trace_on && s.owner != me) return -EBUSY;
    if (trace_on) pace_off(K36TR_REL_STOP);    /* the owner starts again: unpaced */
    if (!hooked) {
        if (sched_tick_hook_register(trace_tick) < 0) return -EAGAIN;
        hooked = 1;
    }
    uint64_t f = irq_save();
    head = tail = count = 0;
    seq = 0;
    recorded = dropped = 0;
    s.gen++;
    s.mode = cfg.mode;
    s.mask = cfg.mask;
    s.flags = cfg.flags;
    s.owner = me;
    s.owner_pid = me->tgid;
    s.owner_cred = *c;
    s.ever = 1;
    s.start_ns = timer_ns();
    pc.hold_id = 0;
    pc.held_total_ns = 0;
    pc.watchdog_releases = 0;
    trace_sched_session_start();
    if (target) mark_traced(target);
    trace_on = 1;
    irq_restore(f);
    if (target) trace_vm_attach(target);  /* agent vm: its regions, if K36TR_M_VM */
    return 0;
}

static long op_status(struct k36_trace_status *uout) {
    struct k36_trace_status st;
    memset(&st, 0, sizeof st);
    uint64_t f = irq_save();
    st.active = trace_on ? 1 : 0;
    st.mode = s.mode;
    st.mask = s.mask;
    st.flags = s.flags;
    st.owner_pid = trace_on ? s.owner_pid : 0;
    st.owner_uid = trace_on ? s.owner_cred.euid : 0;
    st.capacity = CAP;
    st.pending = count;
    st.recorded = recorded;
    st.dropped = dropped;
    irq_restore(f);
    st.ntraced = count_traced();
    return copy_to_user(uout, &st, sizeof st) < 0 ? -EFAULT : 0;
}

long sys_k36_trace_ctl(long op, long arg, long val, long a3, long a4, long a5) {
    (void)a3; (void)a4; (void)a5;
    struct proc *me = cur_proc;
    if (!me || me->kthread) return -EINVAL;
    int owner = trace_on && s.owner == me;
    if (owner) pc.last_alive = timer_ticks();  /* the pacing watchdog: the owner is alive */
    switch (op) {
    case K36TR_START:
        return op_start(me, (const struct k36_trace_config *)arg);
    case K36TR_STOP:
        if (!trace_on) return 0;
        if (!owner && !cred_is_root(&me->cred)) return -EPERM;
        session_stop();
        return 0;
    case K36TR_ATTACH: {
        if (!owner) return trace_on ? -EPERM : -ENOENT;
        if (s.mode != K36TR_MODE_PROC) return -EINVAL;
        struct proc *t = proc_by_pid((int)val);
        if (!t || proc_gone(t)) return -ESRCH;
        if (t == me || !may_trace(&s.owner_cred, t)) return -EPERM;
        mark_traced(t);
        trace_vm_attach(t);               /* agent vm: its regions, if K36TR_M_VM */
        return 0;
    }
    case K36TR_TRACEME:
        if (!trace_on) return -ENOENT;
        if (s.mode != K36TR_MODE_PROC) return -EINVAL;
        if (me == s.owner || !may_trace(&s.owner_cred, me)) return -EPERM;
        mark_traced(me);
        return 0;
    case K36TR_STATUS:
        return op_status((struct k36_trace_status *)arg);
    case K36TR_MASK:
        if (!owner) return -EPERM;
        s.mask = (uint32_t)val;
        return 0;
    case K36TR_PACE:
        if (!owner) return trace_on ? -EPERM : -ENOENT;
        return op_pace(me, (const struct k36_trace_pace *)arg);
    case K36TR_CONTINUE: {
        if (!owner) return trace_on ? -EPERM : -ENOENT;
        uint64_t f = irq_save();
        pc.step_left = val > 1 ? (uint32_t)(val > 1000000 ? 999999 : val - 1) : 0;
        pace_release(K36TR_REL_CONTINUE);
        irq_restore(f);
        return 0;
    }
    case K36TR_PAUSE: {
        if (!owner) return trace_on ? -EPERM : -ENOENT;
        if (!trace_pace) return -EINVAL;
        uint64_t f = irq_save();
        if (!trace_held) pace_hold(0, 0, K36TR_PACE_RUN);
        irq_restore(f);
        return 0;
    }
    case K36TR_PACE_STATUS:
        return op_pace_status((struct k36_trace_pace_status *)arg);
    case K36TR_PING:
        return owner ? 0 : trace_on ? -EPERM : -ENOENT;
    case K36TR_SETSCHED: {
        char name[16];
        if (!cred_is_root(&me->cred)) return -EPERM;
        long n = strncpy_from_user(name, (const char *)arg, sizeof name);
        if (n < 0) return n == -ENAMETOOLONG ? -EINVAL : n;
        return sched_set_policy(name);
    }
    }
    return -EINVAL;
}

#define BATCH 8                      /* events copied out per interrupts-off section */

long sys_k36_trace_read(long ubuf, long max, long timeout_ms, long a3, long a4, long a5) {
    (void)a3; (void)a4; (void)a5;
    struct proc *me = cur_proc;
    if (!s.ever) return -ENOENT;
    if (!me || me->tgid != s.owner_pid) return -EPERM;
    if (trace_on && s.owner == me) pc.last_alive = timer_ticks();
    if (max <= 0) return max == 0 ? 0 : -EINVAL;

    uint64_t f = irq_save();
    if (count == 0 && timeout_ms != 0 && trace_on && s.owner == me) {
        reader_waiting = 1;
        reader_since = timer_ticks();
        int r = timeout_ms > 0 ? wq_sleep_timeout(&readq, 1, (uint64_t)timeout_ms)
                               : wq_sleep(&readq, 1);
        reader_waiting = 0;
        if (r == -EINTR) { irq_restore(f); return -EINTR; }
    }
    irq_restore(f);

    struct k36_trace_event batch[BATCH];
    long done = 0;
    while (done < max) {
        f = irq_save();
        unsigned n = count;
        if (n > BATCH) n = BATCH;
        if ((long)n > max - done) n = (unsigned)(max - done);
        for (unsigned i = 0; i < n; i++) {
            batch[i] = ring[tail];
            tail = (tail + 1) % CAP;
        }
        count -= n;
        irq_restore(f);
        if (!n) break;
        /* Outside the interrupts-off section: copy_to_user may fault a page in. */
        if (copy_to_user((struct k36_trace_event *)ubuf + done, batch, n * sizeof batch[0]) < 0)
            return done ? done : -EFAULT;
        done += n;
    }
    return done;
}

/* ---- round 2: event producers outside this file (kernel/include/kernel/trace.h) ------- */

int trace_event_wanted(uint32_t mask, const struct proc *p) {
    return trace_on && (s.mask & mask) && is_traced(p);
}

void trace_event_init(struct k36_trace_event *e, int kind, const struct proc *p, int cpl) {
    fill_header(e, kind, p, cpl);
}

void trace_event_emit(struct k36_trace_event *e) { emit(e); }

/* ---- extension API for the round-2 hook files (kernel/trace/trace_iosync.c, ...) ----- */

/* An event of mask bit `bit` is wanted for the process on the CPU. */
int trace_ext_wanted(uint32_t bit) {
    return trace_on && (s.mask & bit) && is_traced(cur_proc);
}

/* A header for an event recorded by the kernel on behalf of cur_proc (CPL 0). */
void trace_ext_header(struct k36_trace_event *e, int kind) {
    fill_header(e, kind, cur_proc, 0);
}

void trace_ext_emit(struct k36_trace_event *e) { emit(e); }
