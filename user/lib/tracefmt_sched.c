/* tracefmt_sched - scheduling, process and pacing events as sentences (tracefmt_sched.h).
 * The wording is for a projector in an OSTEP lecture: one event per line, plain words,
 * the numbers that matter. It describes WHAT the scheduler did, never how a policy
 * decides. */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "tracefmt.h"
#include "tracefmt_sched.h"

static const char *(*namer)(int pid);

void tracefmt_sched_set_namer(const char *(*fn)(int pid)) { namer = fn; }

/* The pid of the command the viewer itself started (watch_cmd_pid), so that the first exec
 * of that pid is told as "the viewer starts PROGRAM", not as a call of the viewer's name. */
static int (*starter)(void);
static int started_pid;

void tracefmt_sched_set_starter(int (*fn)(void)) { starter = fn; started_pid = 0; }

static const char *name_of(int pid) {
    const char *n = namer ? namer(pid) : NULL;
    return n && *n ? n : NULL;
}

/* ---- a small string builder ------------------------------------------------------------ */

struct out { char *buf; size_t cap, len; };

static void add(struct out *o, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void add(struct out *o, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    size_t room = o->len < o->cap ? o->cap - o->len : 0;
    int n = vsnprintf(room ? o->buf + o->len : NULL, room, fmt, ap);
    va_end(ap);
    if (n > 0) o->len += (size_t)n;
}

static int finish(struct out *o) {
    if (o->cap) o->buf[o->len < o->cap ? o->len : o->cap - 1] = 0;
    return o->len < o->cap ? (int)o->len : o->cap ? (int)o->cap - 1 : 0;
}

/* "pid 23 (spin)" or, with levels, "pid 23 (spin, level 1)" */
static void who(struct out *o, int pid, const char *comm, int level, int levels) {
    if (pid == 0) { add(o, "the idle task"); return; }
    char c[K36TR_COMM_LEN + 1];
    memcpy(c, comm, K36TR_COMM_LEN);
    c[K36TR_COMM_LEN] = 0;
    if (!c[0]) { const char *n = name_of(pid); if (n) snprintf(c, sizeof c, "%s", n); }
    if (levels) add(o, "pid %d (%s, level %d)", pid, c[0] ? c : "?", level);
    else if (c[0]) add(o, "pid %d (%s)", pid, c);
    else add(o, "pid %d", pid);
}

static void who_pid(struct out *o, int pid) {
    const char *n = name_of(pid);
    if (pid == 0) add(o, "the kernel");
    else if (n) add(o, "pid %d (%s)", pid, n);
    else add(o, "pid %d", pid);
}

static void ms(struct out *o, uint64_t ns) {
    if (ns >= 10000000000ULL) add(o, "%llu s", (unsigned long long)(ns / 1000000000ULL));
    else if (ns >= 1000000ULL) add(o, "%llu ms", (unsigned long long)((ns + 500000) / 1000000ULL));
    else add(o, "%llu us", (unsigned long long)(ns / 1000ULL));
}

static int has_levels(const char *policy) {
    return !strncmp(policy, "mlfq", 4);
}

static void policy_name(char out[9], const char *p) {
    memcpy(out, p, 8);
    out[8] = 0;
}

const char *tfs_wait_what(int w) {
    switch (w) {
    case K36TR_WAIT_SLEEP: return "a timer (sleeping)";
    case K36TR_WAIT_CHILD: return "a child to exit";
    case K36TR_WAIT_PIPE_READ: return "data in a pipe";
    case K36TR_WAIT_PIPE_WRITE: return "room in a pipe";
    case K36TR_WAIT_TTY: return "keyboard input";
    case K36TR_WAIT_DISK: return "the disk";
    case K36TR_WAIT_LOCK: return "a kernel lock";
    case K36TR_WAIT_CONDVAR: return "a condition variable";
    case K36TR_WAIT_SOCKET: return "network data";
    case K36TR_WAIT_POLL: return "one of several descriptors (poll/select)";
    case K36TR_WAIT_SIGNAL: return "a signal";
    case K36TR_WAIT_TRACE: return "trace events";
    case K36TR_WAIT_FUTEX: return "another thread (a pthread lock, condition variable or semaphore)";
    }
    return "an event in the kernel";
}

const char *tfs_stop_why(int why) {
    switch (why) {
    case K36TR_STOP_PREEMPT: return "preempted";
    case K36TR_STOP_YIELD: return "yielded";
    case K36TR_STOP_BLOCK: return "blocked";
    case K36TR_STOP_EXIT: return "exited";
    }
    return "stopped";
}

const char *tfs_kind_name(int kind) {
    switch (kind) {
    case K36TR_EV_SCHED_READY: return "ready";
    case K36TR_EV_SCHED_RUN: return "run";
    case K36TR_EV_SCHED_STOP: return "stop";
    case K36TR_EV_SCHED_PRIO: return "prio";
    case K36TR_EV_PACE_HOLD: return "hold";
    case K36TR_EV_PACE_RELEASE: return "release";
    case K36TR_EV_PROC_FORK: return "fork";
    case K36TR_EV_PROC_EXEC: return "exec";
    case K36TR_EV_PROC_EXIT: return "exit";
    case K36TR_EV_PROC_REAP: return "wait";
    case K36TR_EV_PROC_ORPHAN: return "orphan";
    case K36TR_EV_PROC_SIGNAL: return "signal";
    case K36TR_EV_PROC_SIGACT: return "sigact";
    case K36TR_EV_PROC_THREAD: return "thread";
    }
    return NULL;
}

/* "waiting for its child 23 to exit", "sleeping for 100 ms", "waiting for keyboard input
 * (read on fd 0)" */
static void blocked_on(struct out *o, int waited, int64_t arg, int nr, const char *object) {
    switch (waited) {
    case K36TR_WAIT_SLEEP:
        if (arg > 0) add(o, "sleeping for %lld ms", (long long)arg);
        else add(o, "sleeping");
        return;
    case K36TR_WAIT_CHILD:
        if (arg > 0) add(o, "waiting for its child %lld to exit", (long long)arg);
        else add(o, "waiting for one of its children to exit");
        return;
    case K36TR_WAIT_PIPE_READ:
        add(o, "waiting for data in a pipe (read on fd %lld)", (long long)arg);
        return;
    case K36TR_WAIT_PIPE_WRITE:
        add(o, "waiting for room in a pipe (write on fd %lld; the pipe is full)", (long long)arg);
        return;
    case K36TR_WAIT_TTY:
        add(o, "waiting for keyboard input (read on fd %lld)", (long long)arg);
        return;
    case K36TR_WAIT_DISK: add(o, "waiting for the disk"); return;
    case K36TR_WAIT_LOCK:
        add(o, "waiting for a kernel lock");
        if (arg > 0) { add(o, " held by "); who_pid(o, (int)arg); }
        return;
    case K36TR_WAIT_CONDVAR: add(o, "waiting on a condition variable"); return;
    case K36TR_WAIT_SOCKET: add(o, "waiting for network data (fd %lld)", (long long)arg); return;
    case K36TR_WAIT_POLL: add(o, "waiting for one of several descriptors (poll/select)"); return;
    case K36TR_WAIT_SIGNAL: add(o, "waiting for a signal"); return;
    case K36TR_WAIT_TRACE: add(o, "waiting for trace events"); return;
    case K36TR_WAIT_FUTEX:
        add(o, "waiting for another thread (futex 0x%llx: a pthread mutex, condition variable, "
            "semaphore or join)", (unsigned long long)arg);
        return;
    }
    const char *n = nr >= 0 ? tf_syscall_name(nr) : NULL;
    if (n && object && object[0]) add(o, "waiting in %s() on a %s", n, object);
    else if (n) add(o, "waiting in the system call %s()", n);
    else add(o, "waiting in the kernel");
}

/* The words after "wakes up: " for a process woken from `waited`. */
static void woke_because(struct out *o, int why, int waited) {
    if (why == K36TR_READY_SIGNAL) { add(o, "a signal interrupted its wait"); return; }
    if (why == K36TR_READY_TIMEOUT) {
        add(o, waited == K36TR_WAIT_SLEEP ? "its sleep is over" : "its wait timed out");
        return;
    }
    switch (waited) {
    case K36TR_WAIT_SLEEP: add(o, "its sleep is over"); return;
    case K36TR_WAIT_CHILD: add(o, "a child exited"); return;
    case K36TR_WAIT_PIPE_READ: add(o, "data arrived in the pipe"); return;
    case K36TR_WAIT_PIPE_WRITE: add(o, "there is room in the pipe again"); return;
    case K36TR_WAIT_TTY: add(o, "keyboard input arrived"); return;
    case K36TR_WAIT_DISK: add(o, "the disk finished"); return;
    case K36TR_WAIT_LOCK: add(o, "the lock was released"); return;
    case K36TR_WAIT_CONDVAR: add(o, "the condition variable was signalled"); return;
    case K36TR_WAIT_SOCKET: add(o, "network data arrived"); return;
    case K36TR_WAIT_POLL: add(o, "a descriptor became ready"); return;
    case K36TR_WAIT_SIGNAL: add(o, "a signal arrived"); return;
    case K36TR_WAIT_TRACE: add(o, "trace events arrived"); return;
    case K36TR_WAIT_FUTEX: add(o, "another thread woke it (unlock, signal, post or exit)"); return;
    }
    add(o, "what it waited for happened");
}

static void nready_tail(struct out *o, int n) {
    if (n <= 0) add(o, "; nothing else is ready");
    else if (n == 1) add(o, "; 1 process is ready");
    else add(o, "; %d processes are ready", n);
}

/* ---- the events ------------------------------------------------------------------------- */

static void fmt_ready(struct out *o, const struct k36_trace_event *e, int verbose) {
    who(o, e->pid, e->comm, e->u.ready.level, 0);
    if (e->u.ready.why == K36TR_READY_NEW) {
        add(o, " is new and joins the ready queue");
    } else {
        add(o, " wakes up: ");
        woke_because(o, e->u.ready.why, e->u.ready.waited);
        if (e->u.ready.waker_irq) {
            add(o, " (the %s interrupt woke it)", tf_vector_name(e->u.ready.waker_irq));
        } else if (e->u.ready.waker_pid > 0 && e->u.ready.why == K36TR_READY_WOKEN) {
            add(o, " (woken by ");
            who(o, e->u.ready.waker_pid, e->u.ready.waker_comm, 0, 0);
            add(o, ")");
        }
        if (verbose && e->u.ready.slept_ns) { add(o, "; it waited "); ms(o, e->u.ready.slept_ns); }
        add(o, "; it goes to the ready queue");
    }
    if (verbose) nready_tail(o, e->u.ready.nready);
}

static void fmt_run(struct out *o, const struct k36_trace_event *e, int verbose) {
    char pol[9];
    policy_name(pol, e->u.run.policy);
    int lv = has_levels(pol);
    if (e->pid == 0) {
        add(o, "nothing is ready: the CPU runs the idle task (it halts until the next interrupt)");
        return;
    }
    who(o, e->pid, e->comm, e->u.run.level, lv);
    add(o, " is now running on the CPU");
    if (e->u.run.flags & K36TR_RUNF_FIRST) add(o, " for the first time");
    if (verbose && e->u.run.wait_ns) { add(o, " (it waited "); ms(o, e->u.run.wait_ns); add(o, ")"); }
    int n = e->u.run.nready;
    if (n <= 0) {
        add(o, "; no other process is ready");
    } else {
        add(o, n == 1 ? "; 1 other is ready: " : "; %d others are ready: ", n);
        for (int i = 0; i < e->u.run.nlisted && i < K36TR_READY_LIST; i++) {
            int pid = e->u.run.ready[i];
            const char *nm = name_of(pid);
            if (i) add(o, ", ");
            if (lv && nm) add(o, "%d (%s, level %d)", pid, nm, e->u.run.ready_level[i]);
            else if (lv) add(o, "%d (level %d)", pid, e->u.run.ready_level[i]);
            else if (nm) add(o, "%d (%s)", pid, nm);
            else add(o, "%d", pid);
        }
        if (n > e->u.run.nlisted) add(o, ", ...");
    }
    if (verbose) add(o, "  [policy %s]", pol);
}

static void fmt_stop(struct out *o, const struct k36_trace_event *e, int verbose) {
    who(o, e->pid, e->comm, 0, 0);
    switch (e->u.stop.why) {
    case K36TR_STOP_PREEMPT:
        if (e->u.stop.flags & K36TR_STOPF_HIGHER) {
            add(o, " is preempted after ");
            ms(o, e->u.stop.ran_ns);
            add(o, ": a process with a higher priority is ready; it goes back to the ready queue");
        } else {
            add(o, " used up its time slice (ran ");
            ms(o, e->u.stop.ran_ns);
            add(o, ") and goes to the back of the ready queue");
        }
        break;
    case K36TR_STOP_YIELD:
        add(o, " gives up the CPU (sched_yield) and goes to the back of the ready queue");
        break;
    case K36TR_STOP_BLOCK:
        add(o, " is blocked: ");
        blocked_on(o, e->u.stop.waited, e->u.stop.wait_arg, e->u.stop.syscall_nr, e->u.stop.object);
        break;
    case K36TR_STOP_EXIT: {
        char st[64];
        tf_wait_status(st, sizeof st, e->u.stop.status);
        add(o, " leaves the CPU for good (%s)", st);
        break;
    }
    default:
        add(o, " stops running");
    }
    if (verbose) {
        add(o, "  [CPU time so far %llu ms", (unsigned long long)e->u.stop.cpu_ms);
        if (e->u.stop.why != K36TR_STOP_PREEMPT) { add(o, ", ran "); ms(o, e->u.stop.ran_ns); }
        const char *n = e->u.stop.syscall_nr >= 0 ? tf_syscall_name(e->u.stop.syscall_nr) : NULL;
        if (n && e->u.stop.why == K36TR_STOP_BLOCK) add(o, ", in %s()", n);
        add(o, "]");
    }
}

static void fmt_prio(struct out *o, const struct k36_trace_event *e, int verbose) {
    who(o, e->pid, e->comm, 0, 0);
    if (e->u.prio.why == K36TR_PRIO_DEMOTE)
        add(o, " used up its time allotment at level %d and moves down to level %d (lower priority)",
            e->u.prio.old_level, e->u.prio.new_level);
    else if (e->u.prio.why == K36TR_PRIO_BOOST)
        add(o, " gets a priority boost: back up to level %d (was %d)", e->u.prio.new_level,
            e->u.prio.old_level);
    else
        add(o, " moves from level %d to level %d", e->u.prio.old_level, e->u.prio.new_level);
    if (verbose) add(o, "  [CPU time so far %llu ms]", (unsigned long long)e->u.prio.cpu_ms);
}

static void fmt_fork(struct out *o, const struct k36_trace_event *e) {
    who(o, e->pid, e->comm, 0, 0);
    add(o, " calls fork: new child pid %d, a copy of itself", e->u.fork.child_pid);
    if (e->u.fork.nchildren > 1) add(o, " (it now has %d children)", e->u.fork.nchildren);
}

static void fmt_thread(struct out *o, const struct k36_trace_event *e) {
    if (e->u.thread.op == K36TR_THR_CREATE) {
        add(o, "pid %d creates a new THREAD %d", e->u.thread.creator, e->pid);
        if (e->u.thread.creator != e->u.thread.tgid) add(o, " (in process %d)", e->u.thread.tgid);
        add(o, ": it shares the process's memory and files, has its own stack and registers; "
            "the process has %d threads now", e->u.thread.nthreads);
        return;
    }
    add(o, "thread %d of process %d (%.16s) ends; %d thread%s of the process go%s on", e->pid,
        e->u.thread.tgid, e->comm, e->u.thread.nthreads, e->u.thread.nthreads == 1 ? "" : "s",
        e->u.thread.nthreads == 1 ? "es" : "");
}

static void fmt_exec(struct out *o, const struct k36_trace_event *e) {
    char old[K36TR_COMM_LEN + 1], path[K36TR_PATH_MAX + 1];
    memcpy(old, e->u.exec.old_comm, K36TR_COMM_LEN);
    old[K36TR_COMM_LEN] = 0;
    memcpy(path, e->u.exec.path, K36TR_PATH_MAX);
    path[K36TR_PATH_MAX] = 0;
    const char *dots = (e->u.exec.flags & K36TR_F_TRUNC) ? "..." : "";
    if (starter && e->pid == starter() && started_pid != e->pid) {
        started_pid = e->pid;       /* the viewer forked, then this child called exec */
        add(o, "the viewer starts %s%s as pid %d (it forked, then called exec)", path, dots, e->pid);
        return;
    }
    add(o, "pid %d (%s) calls exec: it now runs %s%s (same pid, new program)", e->pid, old, path, dots);
}

/* "exited with 0", or "was killed by SIGTERM" */
static void status_phrase(char *buf, size_t cap, int status) {
    char st[56];
    tf_wait_status(st, sizeof st, status);
    snprintf(buf, cap, "%s%s", strncmp(st, "killed", 6) ? "" : "was ", st);
}

static void fmt_exit(struct out *o, const struct k36_trace_event *e, int verbose) {
    char st[64];
    status_phrase(st, sizeof st, e->u.pexit.status);
    who(o, e->pid, e->comm, 0, 0);
    add(o, " %s", st);
    if (e->u.pexit.autoreap) {
        add(o, "; its parent ignores SIGCHLD, so it is removed at once (no zombie)");
    } else if (e->u.pexit.ppid > 0) {
        add(o, "; it is a zombie until its parent ");
        who(o, e->u.pexit.ppid, e->u.pexit.parent_comm, 0, 0);
        add(o, " collects it with wait");
    }
    if (e->u.pexit.norphans == 1) add(o, "; its child becomes an orphan");
    else if (e->u.pexit.norphans > 1) add(o, "; its %d children become orphans", e->u.pexit.norphans);
    if (verbose) {
        add(o, "  [CPU time %llu ms, lived ", (unsigned long long)e->u.pexit.cpu_ms);
        ms(o, e->u.pexit.lifetime_ns);
        add(o, "]");
    }
}

static void fmt_reap(struct out *o, const struct k36_trace_event *e) {
    char st[64];
    status_phrase(st, sizeof st, e->u.reap.status);
    who(o, e->pid, e->comm, 0, 0);
    add(o, " collects its child ");
    who(o, e->u.reap.child_pid, e->u.reap.child_comm, 0, 0);
    add(o, " with wait (it %s)", st);
    if (e->u.reap.zombie_ns) { add(o, "; it was a zombie for "); ms(o, e->u.reap.zombie_ns); }
}

static void fmt_orphan(struct out *o, const struct k36_trace_event *e) {
    who(o, e->pid, e->comm, 0, 0);
    add(o, " is an orphan: its parent ");
    who(o, e->u.orphan.old_ppid, e->u.orphan.old_parent_comm, 0, 0);
    add(o, " exited");
    if (e->u.orphan.new_ppid == 1) add(o, "; init (pid 1) adopts it");
    if (e->u.orphan.zombie) add(o, " and collects it (it had already exited)");
}

static void signame(char *b, size_t cap, int sig) {
    const char *n = tf_signal_name(sig);
    if (n) snprintf(b, cap, "%s", n); else snprintf(b, cap, "signal %d", sig);
}

static void fmt_signal(struct out *o, const struct k36_trace_event *e) {
    char s[24];
    signame(s, sizeof s, e->u.sig.sig);
    if (e->u.sig.fault) {
        who(o, e->pid, e->comm, 0, 0);
        add(o, " caused a CPU fault: the kernel sends it %s", s);
    } else if (e->u.sig.sender_pid > 0) {
        who(o, e->u.sig.sender_pid, e->u.sig.sender_comm, 0, 0);
        if (e->u.sig.sender_pid == e->pid) add(o, " sends %s to itself", s);
        else {
            add(o, " sends %s to ", s);
            who(o, e->pid, e->comm, 0, 0);
        }
    } else {
        add(o, "the kernel sends %s to ", s);
        who(o, e->pid, e->comm, 0, 0);
        if (e->u.sig.sig == 2 || e->u.sig.sig == 3) add(o, " (from the terminal: Ctrl+%s)",
                                                         e->u.sig.sig == 2 ? "C" : "\\");
    }
    if (e->u.sig.result == K36TR_SIGR_IGNORED) add(o, "; it ignores it: discarded");
    else if (e->u.sig.result == K36TR_SIGR_BLOCKED) add(o, "; it blocks it for now: it stays pending");
    else add(o, "; pending until it next returns to user mode");
}

static void fmt_sigact(struct out *o, const struct k36_trace_event *e) {
    char s[24];
    signame(s, sizeof s, e->u.sigact.sig);
    who(o, e->pid, e->comm, 0, 0);
    switch (e->u.sigact.action) {
    case K36TR_SIGA_HANDLER:
        add(o, " gets %s: its handler at %#llx runs", s, (unsigned long long)e->u.sigact.handler);
        break;
    case K36TR_SIGA_IGNORE: add(o, " gets %s and ignores it", s); break;
    case K36TR_SIGA_KILL: add(o, " gets %s: the default action terminates it", s); break;
    default: add(o, " gets %s", s);
    }
}

static void fmt_hold(struct out *o, const struct k36_trace_event *e) {
    if (e->u.hold.paced_seq || e->u.hold.paced_kind)
        add(o, "(the system is held after event #%u)", e->u.hold.paced_seq);
    else
        add(o, "(the system is paused)");
}

static void fmt_release(struct out *o, const struct k36_trace_event *e) {
    static const char *why[] = { "", "continue", "delay over", "watchdog", "mode change",
                                 "session ended" };
    add(o, "(the system runs again after ");
    ms(o, e->u.release.held_ns);
    add(o, ": %s", e->u.release.why <= 5 ? why[e->u.release.why] : "?");
    if (e->u.release.deferred) add(o, "; %u processes woke up meanwhile", e->u.release.deferred);
    add(o, ")");
}

int tracefmt_sched(const struct k36_trace_event *ev, char *buf, size_t cap, int verbose) {
    struct out o = { buf, cap, 0 };
    if (cap) buf[0] = 0;
    switch (ev->kind) {
    case K36TR_EV_SCHED_READY: fmt_ready(&o, ev, verbose); break;
    case K36TR_EV_SCHED_RUN: fmt_run(&o, ev, verbose); break;
    case K36TR_EV_SCHED_STOP: fmt_stop(&o, ev, verbose); break;
    case K36TR_EV_SCHED_PRIO: fmt_prio(&o, ev, verbose); break;
    case K36TR_EV_PACE_HOLD: fmt_hold(&o, ev); break;
    case K36TR_EV_PACE_RELEASE: fmt_release(&o, ev); break;
    case K36TR_EV_PROC_FORK: fmt_fork(&o, ev); break;
    case K36TR_EV_PROC_EXEC: fmt_exec(&o, ev); break;
    case K36TR_EV_PROC_EXIT: fmt_exit(&o, ev, verbose); break;
    case K36TR_EV_PROC_REAP: fmt_reap(&o, ev); break;
    case K36TR_EV_PROC_ORPHAN: fmt_orphan(&o, ev); break;
    case K36TR_EV_PROC_SIGNAL: fmt_signal(&o, ev); break;
    case K36TR_EV_PROC_SIGACT: fmt_sigact(&o, ev); break;
    case K36TR_EV_PROC_THREAD: fmt_thread(&o, ev); break;
    default: return 0;
    }
    return finish(&o);
}
