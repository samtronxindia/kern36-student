/* narrate - tell what the kernel does, one plain sentence per event.
 *
 *   narrate [-k KINDS] [-v] [-T] [-s MS | -S] [-o FILE] [-d SEC] CMD [ARG...]
 *   narrate ... -p PID
 *   narrate ... -a                        (the whole system; root)
 *
 * For example (narrate /usr/demo/proc-fork-wait):
 *   [  0.004] pid 31 (proc-fork-wait) calls fork: new child pid 32, a copy of itself
 *   [  0.004] pid 32 (proc-fork-wait) is new and joins the ready queue
 *   [  0.005] pid 31 (proc-fork-wait) is blocked: waiting for its child 32 to exit
 *   [  0.005] pid 32 (proc-fork-wait) is now running on the CPU for the first time; ...
 *
 * Every event kind of kern36's tracer is described: scheduling and processes (this
 * program's own sentences, user/lib/tracefmt_sched.c), memory and I/O (the formatters
 * tracefmt_vm and tracefmt_iosync of those areas), and the classic kinds of ktrace
 * (system calls, interrupts, faults, context switches). The time in brackets is seconds
 * since narrate started, with the time the system was held (slow motion, steps) taken out.
 * Options, keys and the legend: narrate -h; manual page narrate(1). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <k36_trace.h>
#include "tracefmt.h"
#include "tracefmt_sched.h"
#include "watch.h"

#define M_VM     0x0400u          /* round-2 mask bits of the other areas (k36_trace.h) */
#define M_ALLOC  0x0800u
#define M_SYNC   0x1000u
#define M_BLKIO  0x2000u
#define M_FS     0x4000u

static uint64_t show;             /* bit k: print events of kind k */
static int no_times;
static int verbose;

#define KR(a, b) ((~0ULL >> (63 - (b))) & ~((1ULL << (a)) - 1))   /* bits a..b: kinds a to b */

static const struct kindname {
    const char *name;
    uint32_t mask;
    uint64_t kinds;
    const char *what;
} kinds[] = {
    { "sched",   K36TR_M_SCHED, KR(16, 23), "scheduling: ready, run, stop, prio" },
    { "ready",   K36TR_M_SCHED, 1ULL << 16, "a process becomes ready to run" },
    { "run",     K36TR_M_SCHED, 1ULL << 17, "the scheduler picks a process" },
    { "stop",    K36TR_M_SCHED, 1ULL << 18, "a process stops running (and why)" },
    { "prio",    K36TR_M_SCHED, 1ULL << 19, "a priority level changes (MLFQ)" },
    { "proc",    K36TR_M_PROC,  KR(24, 31), "processes: fork, exec, exit, wait, orphan, signal, threads" },
    { "fork",    K36TR_M_PROC,  1ULL << 24, "fork" },
    { "exec",    K36TR_M_PROC,  1ULL << 25, "exec" },
    { "exit",    K36TR_M_PROC,  1ULL << 26, "exit (the process becomes a zombie)" },
    { "wait",    K36TR_M_PROC,  1ULL << 27, "a parent collects a zombie with wait" },
    { "orphan",  K36TR_M_PROC,  1ULL << 28, "a child is adopted by init" },
    { "signal",  K36TR_M_PROC,  (1ULL << 29) | (1ULL << 30), "signals sent and acted on" },
    { "thread",  K36TR_M_PROC,  1ULL << 31, "a thread is created or ends" },
    { "vm",      M_VM,          KR(32, 47), "virtual memory (page faults, mappings)" },
    { "alloc",   M_ALLOC,       KR(32, 47), "memory allocation" },
    { "sync",    M_SYNC,        KR(48, 63) | KR(8, 10), "locks and condition variables (kernel and pthreads)" },
    { "futex",   M_SYNC,        KR(8, 10), "threads waiting for / waking each other (pthreads)" },
    { "blkio",   M_BLKIO,       KR(48, 63), "disk I/O" },
    { "fs",      M_FS,          KR(48, 63), "the file system and its journal" },
    { "syscall", K36TR_M_SYSCALL, (1ULL << 1) | (1ULL << 2), "system calls" },
    { "irq",     K36TR_M_IRQ | K36TR_M_IRET, (1ULL << 3) | (1ULL << 5), "hardware interrupts" },
    { "timer",   K36TR_M_IRQ | K36TR_M_IRET | K36TR_M_TIMER, (1ULL << 3) | (1ULL << 5), "timer ticks too" },
    { "fault",   K36TR_M_EXCEPTION, 1ULL << 4, "CPU exceptions (page faults ...)" },
    { "switch",  K36TR_M_CTXSW, 1ULL << 6, "context switches (as ktrace shows them)" },
};
#define NKINDS ((int)(sizeof kinds / sizeof kinds[0]))

static void usage(void) {
    fprintf(stderr,
            "usage: narrate [-k KINDS] [-v] [-T] [-s MS | -S] [-o FILE] [-d SEC] "
            "[-p PID | -a | CMD [ARG...]]\n"
            "  -k KINDS  comma-separated (default sched,proc,vm,sync,blkio,fs):\n");
    for (int i = 0; i < NKINDS; i++) fprintf(stderr, "              %-8s %s\n", kinds[i].name, kinds[i].what);
    fprintf(stderr, "              all      everything above\n"
                    "  -T        no times\n");
    watch_usage();
    fprintf(stderr,
            "words used:\n"
            "  ready queue  the processes that could run and wait for the CPU\n"
            "  time slice   how long the policy lets a process run before the next one (RR: 10 ms)\n"
            "  blocked      waiting for something (a key, a child, a timer); not in the ready queue\n"
            "  idle task    what the CPU runs when nothing is ready: it halts until an interrupt\n"
            "  level        MLFQ priority (0 = highest); a process moves down when it used its\n"
            "               allotment, and a boost moves everybody back to level 0\n"
            "  zombie       a process that exited but whose parent has not called wait yet\n"
            "  orphan       a process whose parent exited; init (pid 1) adopts it\n"
            "  held         slow motion or a step: nothing runs but the viewer until it continues\n");
    exit(2);
}

static int parse_kinds(char *list, uint32_t *mask) {
    *mask = 0;
    show = 0;
    for (char *save, *n = strtok_r(list, ",", &save); n; n = strtok_r(NULL, ",", &save)) {
        if (!strcmp(n, "all")) {
            for (int i = 0; i < NKINDS; i++) { *mask |= kinds[i].mask; show |= kinds[i].kinds; }
            *mask |= K36TR_M_EXIT;
            show |= 1ULL << 7;
            continue;
        }
        int i;
        for (i = 0; i < NKINDS; i++) if (!strcmp(kinds[i].name, n)) break;
        if (i == NKINDS) { fprintf(stderr, "narrate: unknown kind '%s'\n", n); return -1; }
        *mask |= kinds[i].mask;
        show |= kinds[i].kinds;
    }
    return 0;
}

static int own_opt(int c, const char *arg, void *ctx) {
    struct watch_opts *o = ctx;
    if (c == 'T') { no_times = 1; return 0; }
    if (c == 'k') {
        char buf[256];
        snprintf(buf, sizeof buf, "%s", arg);
        return parse_kinds(buf, &o->mask);
    }
    return -1;
}

/* ---- the classic kinds (1-7), as sentences ----------------------------------------------- */

static void who(char *b, size_t cap, const struct k36_trace_event *e) {
    if (e->pid == 0) snprintf(b, cap, "the idle task");
    else snprintf(b, cap, "pid %d (%.16s)", e->pid, e->comm);
}

static int classic(const struct k36_trace_event *e, char *out, size_t cap) {
    char w[48], d[400];
    who(w, sizeof w, e);
    switch (e->kind) {
    case K36TR_EV_SYSCALL_ENTER:
        tf_format_call(d, sizeof d, e, NULL);
        return snprintf(out, cap, "%s asks the kernel: %s", w, d);
    case K36TR_EV_SYSCALL_EXIT: {
        char r[128];
        tf_format_ret(r, sizeof r, e->u.ret.nr, e->u.ret.ret);
        const char *n = tf_syscall_name(e->u.ret.nr);
        return snprintf(out, cap, "the kernel answers %s: %s returns %s", w, n ? n : "the call", r);
    }
    case K36TR_EV_IRQ:
        return snprintf(out, cap, "the %s interrupt (vector %#x) arrives while %s runs%s",
                        tf_vector_name(e->u.intr.vector), e->u.intr.vector, w,
                        e->cpl == 3 ? " in user mode" : " in the kernel");
    case K36TR_EV_EXCEPTION:
        if (e->u.intr.vector == 14) {
            tf_pf_error(d, sizeof d, e->u.intr.error, 0);
            return snprintf(out, cap, "%s causes a page fault at address %#llx (%s)", w,
                            (unsigned long long)e->u.intr.cr2, d);
        }
        return snprintf(out, cap, "%s causes the CPU exception %s (%s)", w,
                        tf_exception_mnemonic(e->u.intr.vector) ? tf_exception_mnemonic(e->u.intr.vector) : "?",
                        tf_vector_name(e->u.intr.vector));
    case K36TR_EV_IRET:
        return snprintf(out, cap, "the kernel finished handling %s for %s; back to %s",
                        e->u.intr.vector < 32 ? "the exception" : "the interrupt", w,
                        e->u.intr.error == 3 ? "user mode" : "the kernel");
    case K36TR_EV_CTXSW:
        return snprintf(out, cap, "context switch: %s -> pid %d (%.16s)", w, e->u.sw.to_pid, e->u.sw.to_comm);
    case K36TR_EV_EXIT:
        tf_wait_status(d, sizeof d, e->u.exit.status);
        return snprintf(out, cap, "%s %s", w, d);
    }
    return 0;
}

static int on_event(const struct k36_trace_event *e, void *arg) {
    (void)arg;
    int pace = e->kind == K36TR_EV_PACE_HOLD || e->kind == K36TR_EV_PACE_RELEASE;
    if (!pace && (e->kind >= 64 || !((show >> e->kind) & 1))) return 0;
    char line[640];
    int n = tracefmt_sched(e, line, sizeof line, verbose);
    if (!n) n = tracefmt_vm(e, line, sizeof line, verbose);
    if (!n) n = tracefmt_iosync(e, line, sizeof line, verbose);
    if (!n) n = classic(e, line, sizeof line);
    if (!n) {
        if (!verbose) return 0;
        snprintf(line, sizeof line, "event of kind %d (pid %d): no description available", e->kind, e->pid);
    }
    if (no_times) {
        watch_printf("%s\n", line);
    } else {
        uint64_t t = watch_time_ns(e);
        watch_printf("[%3llu.%03llu] %s\n", (unsigned long long)(t / 1000000000ULL),
                     (unsigned long long)(t / 1000000ULL % 1000), line);
    }
    return 0;
}

int main(int argc, char **argv) {
    struct watch_opts o;
    watch_init(&o, "narrate", K36TR_M_SCHED | K36TR_M_PROC | M_VM | M_SYNC | M_BLKIO | M_FS);
    show = (KR(16, 63) & ~((1ULL << 22) | (1ULL << 23))) | KR(8, 10);
    if (watch_getopt(&o, argc, argv, "k:T", own_opt, &o) < 0) usage();
    verbose = o.verbose;
    o.pace_kinds = show;
    tracefmt_sched_set_namer(watch_comm);
    tracefmt_sched_set_starter(watch_cmd_pid);
    return watch_run(&o, on_event, NULL);
}
