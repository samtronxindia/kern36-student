/* ktrace - watch the CPU enter and leave the kernel (ring 0), live.
 *
 *   ktrace [-c] [-t] [-a] [-k KINDS] [-d SECONDS]                 the whole system (root)
 *   ktrace [-c] [-t] [-a] [-k KINDS] [-d SECONDS] -p PID          one process (+ children)
 *   ktrace [-c] [-t] [-a] [-k KINDS] [-d SECONDS] CMD [ARG...]    run CMD and watch it
 *
 * One line per event, for example
 *   [   12.345678] sh(18)       ring3 -> ring0  syscall  write(1, "hi\n", 3)
 *   [   12.345702] sh(18)       ring0 -> ring3  return   3  (write)
 *   [   12.350113] hello(31)    ring3 -> ring0  fault    #PF addr=0x7ffe0000 rip=0x4011a2 (write, not present)
 *   [   12.350200] --                           switch   sh(18) -> hello(31)  (sh sleeps)
 * "ring3 -> ring0" is the CPU switching from user mode (CPL 3) to kernel mode (CPL 0):
 * the `syscall` instruction, a hardware interrupt or an exception did it. An interrupt
 * that arrives while the kernel itself runs is "ring0 -> ring0". The records come from
 * the kernel's trace buffer (k36_trace_read; docs/tracing.md). The timer interrupt fires
 * 1000 times a second, so it is left out unless -t (or -a) asks for it. */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/wait.h>
#include <k36_trace.h>
#include "tracefmt.h"

static void usage(void) {
    fprintf(stderr,
            "usage: ktrace [-c] [-t] [-a] [-k KINDS] [-d SECONDS] [-p PID | CMD [ARG...]]\n"
            "  KINDS: comma-separated syscall,irq,timer,fault,iret,switch,exit\n"
            "  -c per-second counts  -t include timer ticks  -a everything\n");
    exit(2);
}

static volatile sig_atomic_t stop_requested;
static void on_signal(int sig) { (void)sig; stop_requested = 1; }

static int self;                        /* our own pid: switches to us are folded */
static int summary;

static unsigned parse_kinds(char *list) {
    static const struct { const char *name; unsigned bits; } k[] = {
        {"syscall", K36TR_M_SYSCALL}, {"irq", K36TR_M_IRQ}, {"timer", K36TR_M_TIMER | K36TR_M_IRQ},
        {"fault", K36TR_M_EXCEPTION}, {"exception", K36TR_M_EXCEPTION}, {"iret", K36TR_M_IRET},
        {"switch", K36TR_M_CTXSW}, {"exit", K36TR_M_EXIT}, {"all", K36TR_M_ALL},
    };
    unsigned m = 0;
    for (char *save, *n = strtok_r(list, ",", &save); n; n = strtok_r(NULL, ",", &save)) {
        size_t i;
        for (i = 0; i < sizeof k / sizeof k[0]; i++) if (!strcmp(k[i].name, n)) break;
        if (i == sizeof k / sizeof k[0]) {
            fprintf(stderr, "ktrace: unknown kind '%s'\n", n);
            usage();
        }
        m |= k[i].bits;
    }
    return m;
}

/* ---- one line per event --------------------------------------------------------------- */

static void who(char *buf, size_t cap, const char *comm, int pid) {
    snprintf(buf, cap, "%.15s(%d)", comm, pid);
}

static void stamp(uint64_t ns) {
    printf("[%5lu.%06lu] ", (unsigned long)(ns / 1000000000), (unsigned long)(ns / 1000 % 1000000));
}

static const char *dir_in(int cpl) { return cpl == 3 ? "ring3 -> ring0" : "ring0 -> ring0"; }

/* Context switches through ktrace itself (A -> ktrace, then ktrace -> B) are shown as one
 * switch A -> B: otherwise every wake-up of the viewer would add two lines. */
static int folded_pid = -1;
static char folded_comm[K36TR_COMM_LEN];
static char folded_state;

static void print_switch(uint64_t ts, const char *fc, int fp, char state, const char *tc, int tp) {
    char a[40], b[40];
    who(a, sizeof a, fc, fp);
    who(b, sizeof b, tc, tp);
    stamp(ts);
    if (fp == 0) {                      /* the idle thread runs only while nobody can */
        printf("%-12s %-14s  %-8s %s -> %s  (%.15s woke up)\n", "--", "", "switch", a, b, tc);
        return;
    }
    const char *why = state == 'S' ? "sleeps" : state == 'Z' ? "exited" : "preempted";
    printf("%-12s %-14s  %-8s %s -> %s  (%.15s %s)\n", "--", "", "switch", a, b, fc, why);
}

static void print_event(const struct k36_trace_event *e) {
    char w[40], d[512];
    who(w, sizeof w, e->comm, e->pid);
    switch (e->kind) {
    case K36TR_EV_SYSCALL_ENTER:
        tf_format_call(d, sizeof d, e, NULL);
        stamp(e->ts_ns);
        printf("%-12s %-14s  %-8s %s\n", w, dir_in(3), "syscall", d);
        break;
    case K36TR_EV_SYSCALL_EXIT: {
        char r[128];
        tf_format_ret(r, sizeof r, e->u.ret.nr, e->u.ret.ret);
        const char *n = tf_syscall_name(e->u.ret.nr);
        stamp(e->ts_ns);
        if (n) printf("%-12s %-14s  %-8s %s  (%s)\n", w, "ring0 -> ring3", "return", r, n);
        else printf("%-12s %-14s  %-8s %s  (syscall_%d)\n", w, "ring0 -> ring3", "return", r, e->u.ret.nr);
        break;
    }
    case K36TR_EV_IRQ:
        stamp(e->ts_ns);
        printf("%-12s %-14s  %-8s %#x %s\n", w, dir_in(e->cpl), "irq", e->u.intr.vector,
               tf_vector_name(e->u.intr.vector));
        break;
    case K36TR_EV_EXCEPTION: {
        unsigned v = e->u.intr.vector;
        const char *m = tf_exception_mnemonic(v);
        const char *what = (v == 1 || v == 3 || v == 4) ? "trap" : "fault";
        stamp(e->ts_ns);
        if (v == 14) {
            char pf[64];
            tf_pf_error(pf, sizeof pf, e->u.intr.error, 0);
            printf("%-12s %-14s  %-8s #PF addr=%#llx rip=%#llx (%s)\n", w, dir_in(e->cpl), what,
                   (unsigned long long)e->u.intr.cr2, (unsigned long long)e->u.intr.rip, pf);
        } else {
            printf("%-12s %-14s  %-8s %s %s rip=%#llx error=%#llx\n", w, dir_in(e->cpl), what,
                   m ? m : "#?", tf_vector_name(v), (unsigned long long)e->u.intr.rip,
                   (unsigned long long)e->u.intr.error);
        }
        break;
    }
    case K36TR_EV_IRET: {
        unsigned v = e->u.intr.vector;
        stamp(e->ts_ns);
        printf("%-12s %-14s  %-8s ", w, e->u.intr.error == 3 ? "ring0 -> ring3" : "ring0 -> ring0", "iret");
        if (v < 32) printf("after %s\n", tf_exception_mnemonic(v) ? tf_exception_mnemonic(v) : "#?");
        else printf("after irq %#x %s\n", v, tf_vector_name(v));
        break;
    }
    case K36TR_EV_CTXSW:
        if (e->u.sw.to_pid == self && e->pid != self) {     /* A -> ktrace: remember A */
            folded_pid = e->pid;
            memcpy(folded_comm, e->comm, sizeof folded_comm);
            folded_state = e->u.sw.from_state;
            break;
        }
        if (e->pid == self) {                              /* ktrace -> B: print A -> B */
            if (folded_pid >= 0 && folded_pid != e->u.sw.to_pid)
                print_switch(e->ts_ns, folded_comm, folded_pid, folded_state, e->u.sw.to_comm,
                             e->u.sw.to_pid);
            folded_pid = -1;
            break;
        }
        print_switch(e->ts_ns, e->comm, e->pid, e->u.sw.from_state, e->u.sw.to_comm, e->u.sw.to_pid);
        break;
    case K36TR_EV_EXIT: {
        char st[64];
        tf_wait_status(st, sizeof st, e->u.exit.status);
        stamp(e->ts_ns);
        printf("%-12s %-14s  %-8s %s\n", w, "", "exit", st);
        break;
    }
    }
}

/* ---- -c: counts per second ------------------------------------------------------------ */

static uint64_t cur_sec = ~0ULL;
static unsigned long n_sys, n_fault, n_switch, n_irq, n_exit;
static unsigned long per_vec[256];

static void flush_second(void) {
    if (cur_sec == ~0ULL) return;
    printf("[%6llus] syscalls %lu  faults %lu  switches %lu  exits %lu  irqs %lu",
           (unsigned long long)cur_sec, n_sys, n_fault, n_switch, n_exit, n_irq);
    int first = 1;
    for (int v = 32; v < 256; v++) {
        if (!per_vec[v]) continue;
        printf("%s%#x %s %lu", first ? " (" : ", ", v, tf_vector_name((unsigned)v), per_vec[v]);
        first = 0;
    }
    printf("%s\n", first ? "" : ")");
    n_sys = n_fault = n_switch = n_irq = n_exit = 0;
    memset(per_vec, 0, sizeof per_vec);
}

static void count_event(const struct k36_trace_event *e) {
    uint64_t sec = e->ts_ns / 1000000000;
    if (sec != cur_sec) {
        flush_second();
        cur_sec = sec;
    }
    switch (e->kind) {
    case K36TR_EV_SYSCALL_ENTER: n_sys++; break;
    case K36TR_EV_EXCEPTION: n_fault++; break;
    case K36TR_EV_IRQ: n_irq++; per_vec[e->u.intr.vector & 0xFF]++; break;
    case K36TR_EV_CTXSW: if (e->pid != self && e->u.sw.to_pid != self) n_switch++; break;
    case K36TR_EV_EXIT: n_exit++; break;
    }
}

/* ---- main loop -------------------------------------------------------------------------- */

static uint32_t next_seq;
static struct k36_trace_event evbuf[128];

static long drain(long timeout_ms) {
    long n = k36_trace_read(evbuf, 128, timeout_ms);
    if (n < 0) return errno == EINTR ? 0 : -1;
    for (long i = 0; i < n; i++) {
        const struct k36_trace_event *e = &evbuf[i];
        if (e->seq != next_seq)
            printf("--- %u events lost (the trace buffer was full) ---\n", e->seq - next_seq);
        next_seq = e->seq + 1;
        if (summary) count_event(e); else print_event(e);
    }
    fflush(stdout);
    return n;
}

static long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000;
}

int main(int argc, char **argv) {
    unsigned mask = 0;
    int have_mask = 0, timer = 0, all = 0, pid = 0, c;
    long seconds = 0;
    while ((c = getopt(argc, argv, "+ctak:d:p:h")) != -1) {
        switch (c) {
        case 'c': summary = 1; break;
        case 't': timer = 1; break;
        case 'a': all = 1; break;
        case 'k': mask |= parse_kinds(optarg); have_mask = 1; break;
        case 'd': seconds = atol(optarg); if (seconds <= 0) usage(); break;
        case 'p': pid = atoi(optarg); if (pid <= 0) usage(); break;
        default: usage();
        }
    }
    if (pid && optind < argc) usage();
    if (!have_mask)
        mask = summary ? K36TR_M_ALL
                       : K36TR_M_SYSCALL | K36TR_M_IRQ | K36TR_M_EXCEPTION | K36TR_M_IRET |
                         K36TR_M_CTXSW | K36TR_M_EXIT;
    if (timer) mask |= K36TR_M_TIMER | K36TR_M_IRQ;
    if (all) mask = K36TR_M_ALL;
    self = getpid();

    int cmd = optind < argc;
    struct k36_trace_config cfg = { (pid || cmd) ? K36TR_MODE_PROC : K36TR_MODE_SYSTEM, mask,
                                    (pid || cmd) ? K36TR_FOLLOW : 0, pid };
    if (k36_trace_ctl(K36TR_START, &cfg, 0) < 0) {
        if (errno == ENOSYS) fprintf(stderr, "ktrace: needs kern36's tracing system calls (k36_trace_ctl)\n");
        else if (errno == EBUSY) fprintf(stderr, "ktrace: another program is tracing (one session at a time)\n");
        else if (errno == EPERM && !pid)
            fprintf(stderr, "ktrace: watching the whole system needs root: try 'sudo ktrace', "
                            "or 'ktrace CMD' for a command of your own\n");
        else if (errno == EPERM) fprintf(stderr, "ktrace: %d: not your process\n", pid);
        else if (errno == ESRCH) fprintf(stderr, "ktrace: %d: no such process\n", pid);
        else fprintf(stderr, "ktrace: k36_trace_ctl: %s\n", strerror(errno));
        return 1;
    }

    int child = 0, child_status = 0, child_done = 0;
    if (cmd) {
        fflush(NULL);
        child = fork();
        if (child < 0) { perror("ktrace: fork"); return 1; }
        if (child == 0) {
            if (k36_trace_ctl(K36TR_TRACEME, NULL, 0) < 0) _exit(127);
            execvp(argv[optind], argv + optind);
            fprintf(stderr, "ktrace: %s: %s\n", argv[optind], strerror(errno));
            _exit(127);
        }
        signal(SIGINT, SIG_IGN);
        signal(SIGQUIT, SIG_IGN);
    } else {
        signal(SIGINT, on_signal);
        signal(SIGTERM, on_signal);
        if (!summary)
            fprintf(stderr, "ktrace: tracing %s; Ctrl+C stops\n", pid ? "the process" : "the whole system");
    }

    long t_end = seconds ? now_ms() + seconds * 1000 : 0;
    for (;;) {
        long n = drain(100);
        if (n < 0) { perror("ktrace: k36_trace_read"); break; }
        if (stop_requested || (t_end && now_ms() >= t_end)) break;
        if (n > 0) continue;
        struct k36_trace_status st;
        memset(&st, 0, sizeof st);
        k36_trace_ctl(K36TR_STATUS, &st, 0);
        if (child && !child_done && waitpid(child, &child_status, WNOHANG) == child) child_done = 1;
        if (child && child_done && st.ntraced == 0 && st.pending == 0) break;
        if (pid && st.ntraced == 0) break;
    }
    k36_trace_ctl(K36TR_STOP, NULL, 0);
    while (drain(0) > 0) ;
    struct k36_trace_status st;           /* the counters survive the end of the session */
    memset(&st, 0, sizeof st);
    k36_trace_ctl(K36TR_STATUS, &st, 0);
    if (summary) flush_second();
    fprintf(stderr, "ktrace: %llu events, %llu lost\n", (unsigned long long)st.recorded,
            (unsigned long long)st.dropped);
    if (child) {
        if (!child_done) waitpid(child, &child_status, 0);
        return WIFEXITED(child_status) ? WEXITSTATUS(child_status) : 128 + WTERMSIG(child_status);
    }
    return 0;
}
