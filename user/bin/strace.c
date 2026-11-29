/* strace - show the system calls a program makes, using kern36's kernel tracing.
 *
 *   strace [-f] [-c] [-o FILE] [-e NAME,NAME...] CMD [ARG...]
 *   strace [-f] [-c] [-o FILE] [-e NAME,NAME...] -p PID
 *
 * How it works (docs/tracing.md): strace starts a tracing session in the kernel
 * (k36_trace_ctl K36TR_START), forks, and the child marks itself as traced (K36TR_TRACEME)
 * and executes CMD. From then on the kernel records every system call the child enters and
 * leaves - number, arguments, the first 32 bytes of path names and write buffers, the
 * return value - into its trace buffer, and strace reads those records
 * (k36_trace_read) and prints them. Unlike Linux strace (ptrace), the traced program is
 * never stopped: the kernel just writes records and strace prints them a little later.
 *
 * System call names come from the kernel's own list (syscall_list.h, via user/lib/
 * tracefmt.c), so a system call added to it later is shown by name after a rebuild. */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <k36_trace.h>
#include "tracefmt.h"

static void usage(void) {
    fprintf(stderr, "usage: strace [-f] [-c] [-o FILE] [-e NAME,NAME...] CMD [ARG...]\n"
                    "       strace [-f] [-c] [-o FILE] [-e NAME,NAME...] -p PID\n");
    exit(2);
}

static FILE *out;
static int follow, summary, main_pid;
static volatile sig_atomic_t stop_requested;

/* -e: the selected system call numbers (none selected = all) */
#define MAXSEL 64
static int sel[MAXSEL], nsel;

static int selected(int nr) {
    if (!nsel) return 1;
    for (int i = 0; i < nsel; i++) if (sel[i] == nr) return 1;
    return 0;
}

static void parse_selection(char *list) {
    if (!strncmp(list, "trace=", 6)) list += 6;
    for (char *save, *n = strtok_r(list, ",", &save); n; n = strtok_r(NULL, ",", &save)) {
        int nr = tf_syscall_number(n);
        if (nr < 0 && !strncmp(n, "syscall_", 8)) nr = atoi(n + 8);
        if (nr < 0) {
            fprintf(stderr, "strace: invalid system call '%s'\n", n);
            exit(2);
        }
        if (nsel < MAXSEL) sel[nsel++] = nr;
    }
}

/* ---- the -c summary ----------------------------------------------------------------- */

struct stat_ent { int nr; unsigned long calls, errors; uint64_t ns; };
static struct stat_ent stats[512];
static int nstats;

static void count_call(int nr, int64_t ret, uint64_t ns) {
    struct stat_ent *s = NULL;
    for (int i = 0; i < nstats; i++) if (stats[i].nr == nr) { s = &stats[i]; break; }
    if (!s) {
        if (nstats == (int)(sizeof stats / sizeof stats[0])) return;
        s = &stats[nstats++];
        memset(s, 0, sizeof *s);
        s->nr = nr;
    }
    s->calls++;
    if (ret < 0 && ret >= -4095) s->errors++;
    s->ns += ns;
}

static int by_time(const void *a, const void *b) {
    const struct stat_ent *x = a, *y = b;
    if (x->ns != y->ns) return x->ns < y->ns ? 1 : -1;
    return x->calls < y->calls ? 1 : x->calls > y->calls ? -1 : 0;
}

static void print_summary(void) {
    uint64_t total_ns = 0;
    unsigned long calls = 0, errors = 0;
    for (int i = 0; i < nstats; i++) {
        total_ns += stats[i].ns;
        calls += stats[i].calls;
        errors += stats[i].errors;
    }
    qsort(stats, (size_t)nstats, sizeof stats[0], by_time);
    const char *rule = "------ ----------- ----------- --------- --------- ----------------\n";
    fprintf(out, "%% time     seconds  usecs/call     calls    errors syscall\n%s", rule);
    for (int i = 0; i < nstats; i++) {
        struct stat_ent *s = &stats[i];
        /* integer arithmetic only: user programs may be built without floating point */
        unsigned long pct = total_ns ? (unsigned long)(s->ns * 10000 / total_ns) : 0;
        const char *name = tf_syscall_name(s->nr);
        char nb[32];
        if (!name) { snprintf(nb, sizeof nb, "syscall_%d", s->nr); name = nb; }
        char err[16] = "";
        if (s->errors) snprintf(err, sizeof err, "%lu", s->errors);
        fprintf(out, "%3lu.%02lu %4lu.%06lu %11lu %9lu %9s %s\n", pct / 100, pct % 100,
                (unsigned long)(s->ns / 1000000000), (unsigned long)(s->ns / 1000 % 1000000),
                (unsigned long)(s->ns / 1000 / s->calls), s->calls, err, name);
    }
    char err[16] = "";
    if (errors) snprintf(err, sizeof err, "%lu", errors);
    fprintf(out, "%s100.00 %4lu.%06lu %11s %9lu %9s total\n", rule,
            (unsigned long)(total_ns / 1000000000), (unsigned long)(total_ns / 1000 % 1000000),
            "", calls, err);
}

/* ---- printing calls ------------------------------------------------------------------
 * A call is printed when it returns, so that its result goes on the same line. If another
 * process's event arrives first (strace -f), the call is printed as "<unfinished ...>"
 * and its result later as "<... NAME resumed>", as Linux strace does. */

#define MAXPEND 64
struct pending { int pid, used, unfinished; struct k36_trace_event enter; };
static struct pending pend[MAXPEND];

static struct pending *pending_for(int pid, int create) {
    struct pending *free_slot = NULL;
    for (int i = 0; i < MAXPEND; i++) {
        if (pend[i].used && pend[i].pid == pid) return &pend[i];
        if (!pend[i].used && !free_slot) free_slot = &pend[i];
    }
    if (!create || !free_slot) return NULL;
    memset(free_slot, 0, sizeof *free_slot);
    free_slot->pid = pid;
    free_slot->used = 1;
    return free_slot;
}

static void prefix(int pid) {
    if (follow && pid != main_pid) fprintf(out, "[pid %5d] ", pid);
}

static void print_line(int pid, const char *left, const char *right) {
    prefix(pid);
    if (right) fprintf(out, "%-39s = %s\n", left, right);
    else fprintf(out, "%s\n", left);
}

/* Another process has something to say: print pending calls of others as unfinished. */
static void interrupt_others(int pid) {
    char call[512], line[600];
    for (int i = 0; i < MAXPEND; i++) {
        struct pending *p = &pend[i];
        if (!p->used || p->pid == pid || p->unfinished) continue;
        tf_format_call(call, sizeof call, &p->enter, NULL);
        size_t n = strlen(call);
        if (n && call[n - 1] == ')') call[n - 1] = 0;   /* "read(0, 0x1000, 128" */
        snprintf(line, sizeof line, "%s <unfinished ...>", call);
        print_line(p->pid, line, NULL);
        p->unfinished = 1;
    }
}

static void on_enter(const struct k36_trace_event *e) {
    if (!selected(e->u.sys.nr)) return;
    if (summary) {
        struct pending *p = pending_for(e->pid, 1);
        if (p) { p->enter = *e; p->unfinished = 0; }
        return;
    }
    interrupt_others(e->pid);
    struct pending *p = pending_for(e->pid, 1);
    if (!p) {                           /* too many processes at once: print it right away */
        char call[512];
        tf_format_call(call, sizeof call, e, NULL);
        print_line(e->pid, call, "?");
        return;
    }
    p->enter = *e;
    p->unfinished = 0;
}

static void on_exit_call(const struct k36_trace_event *x) {
    int nr = x->u.ret.nr;
    if (!selected(nr)) return;
    struct pending *p = pending_for(x->pid, 0);
    if (p && p->enter.u.sys.nr != nr) p = NULL;   /* the entry was lost */
    if (summary) {
        count_call(nr, x->u.ret.ret, x->u.ret.dur_ns);
        if (p) p->used = 0;
        return;
    }
    interrupt_others(x->pid);
    char call[512], ret[128];
    tf_format_ret(ret, sizeof ret, nr, x->u.ret.ret);
    if (p && !p->unfinished) {
        tf_format_call(call, sizeof call, &p->enter, x);
    } else {
        const char *name = tf_syscall_name(nr);
        if (name) snprintf(call, sizeof call, "<... %s resumed>)", name);
        else snprintf(call, sizeof call, "<... syscall_%d resumed>)", nr);
    }
    print_line(x->pid, call, ret);
    if (p) p->used = 0;
}

static void on_proc_exit(const struct k36_trace_event *e) {
    struct pending *p = pending_for(e->pid, 0);
    if (p) {                            /* exit, exit_group: they never return */
        if (!summary) {
            char call[512];
            tf_format_call(call, sizeof call, &p->enter, NULL);
            print_line(e->pid, call, "?");
        }
        p->used = 0;
    }
    if (summary) return;
    interrupt_others(e->pid);
    char st[64], line[96];
    tf_wait_status(st, sizeof st, e->u.exit.status);
    snprintf(line, sizeof line, "+++ %s +++", st);
    print_line(e->pid, line, NULL);
}

static uint32_t next_seq;

static void handle(const struct k36_trace_event *e) {
    if (e->seq != next_seq && !summary)     /* -c: one total at the end instead */
        fprintf(out, "strace: %u events lost (the kernel's trace buffer was full)\n",
                e->seq - next_seq);
    next_seq = e->seq + 1;
    switch (e->kind) {
    case K36TR_EV_SYSCALL_ENTER: on_enter(e); break;
    case K36TR_EV_SYSCALL_EXIT: on_exit_call(e); break;
    case K36TR_EV_EXIT: on_proc_exit(e); break;
    }
}

static struct k36_trace_event evbuf[64];

/* Read and print events; returns how many there were, -1 on error. */
static long drain(long timeout_ms) {
    long n = k36_trace_read(evbuf, 64, timeout_ms);
    if (n < 0) return errno == EINTR ? 0 : -1;
    for (long i = 0; i < n; i++) handle(&evbuf[i]);
    if (out != stderr) fflush(out);
    return n;
}

static void on_signal(int sig) { (void)sig; stop_requested = 1; }

static struct k36_trace_status status(void) {
    struct k36_trace_status st;
    memset(&st, 0, sizeof st);
    k36_trace_ctl(K36TR_STATUS, &st, 0);
    return st;
}

int main(int argc, char **argv) {
    int pid = 0, c;
    const char *outfile = NULL;
    while ((c = getopt(argc, argv, "+fco:e:p:h")) != -1) {
        switch (c) {
        case 'f': follow = 1; break;
        case 'c': summary = 1; break;
        case 'o': outfile = optarg; break;
        case 'e': parse_selection(optarg); break;
        case 'p': pid = atoi(optarg); if (pid <= 0) usage(); break;
        default: usage();
        }
    }
    if ((pid != 0) == (optind < argc)) usage();     /* exactly one of -p PID and CMD */
    out = stderr;
    if (outfile && !(out = fopen(outfile, "w"))) {
        fprintf(stderr, "strace: %s: %s\n", outfile, strerror(errno));
        return 1;
    }

    struct k36_trace_config cfg = { K36TR_MODE_PROC, K36TR_M_SYSCALL | K36TR_M_EXIT,
                                    follow ? K36TR_FOLLOW : 0, pid };
    if (k36_trace_ctl(K36TR_START, &cfg, 0) < 0) {
        if (errno == ENOSYS) fprintf(stderr, "strace: needs kern36's tracing system calls (k36_trace_ctl)\n");
        else if (errno == EBUSY) fprintf(stderr, "strace: another program is tracing (one session at a time)\n");
        else if (pid && errno == EPERM) fprintf(stderr, "strace: attach: %d: Operation not permitted (not your process)\n", pid);
        else if (pid && errno == ESRCH) fprintf(stderr, "strace: attach: %d: No such process\n", pid);
        else fprintf(stderr, "strace: k36_trace_ctl: %s\n", strerror(errno));
        return 1;
    }

    int child = 0, child_status = 0, child_done = 0;
    if (pid) {
        main_pid = pid;
        signal(SIGINT, on_signal);
        signal(SIGTERM, on_signal);
        fprintf(stderr, "strace: Process %d attached\n", pid);
    } else {
        fflush(NULL);
        child = fork();
        if (child < 0) { perror("strace: fork"); return 1; }
        if (child == 0) {
            if (k36_trace_ctl(K36TR_TRACEME, NULL, 0) < 0) {
                fprintf(stderr, "strace: k36_trace_ctl(TRACEME): %s\n", strerror(errno));
                _exit(127);
            }
            execvp(argv[optind], argv + optind);
            fprintf(stderr, "strace: %s: %s\n", argv[optind], strerror(errno));
            _exit(127);
        }
        main_pid = child;
        /* Ctrl+C is for the traced program; strace keeps reading until it has exited. */
        signal(SIGINT, SIG_IGN);
        signal(SIGQUIT, SIG_IGN);
    }

    int target_gone = 0;
    for (;;) {
        long n = drain(100);
        if (n < 0) { perror("strace: k36_trace_read"); break; }
        if (stop_requested) break;
        if (n > 0) continue;
        /* Nothing new for a while: is there anything left to wait for? */
        if (child && !child_done && waitpid(child, &child_status, WNOHANG) == child) child_done = 1;
        struct k36_trace_status st = status();
        if (pid && !target_gone && kill(pid, 0) < 0 && errno == ESRCH) target_gone = 1;
        int done = child ? child_done : target_gone;
        if (done && (!follow || st.ntraced == 0) && st.pending == 0) break;
        if (pid && st.ntraced == 0) break;  /* the process (and its children) exited */
    }
    k36_trace_ctl(K36TR_STOP, NULL, 0);
    while (drain(0) > 0) ;
    struct k36_trace_status st = status();  /* the counters survive the end of the session */
    /* Calls that never returned while traced, e.g. the execve of a set-user-ID program
     * (the kernel stops tracing a process that gains privileges; docs/tracing.md). */
    for (int i = 0; i < MAXPEND && !summary; i++) {
        if (!pend[i].used) continue;
        char call[512];
        const char *name = tf_syscall_name(pend[i].enter.u.sys.nr);
        if (pend[i].unfinished) snprintf(call, sizeof call, "<... %s resumed>)", name ? name : "?");
        else tf_format_call(call, sizeof call, &pend[i].enter, NULL);
        print_line(pend[i].pid, call, "?");
    }
    if (summary) print_summary();
    if (st.dropped)
        fprintf(stderr, "strace: %llu events were lost because the trace buffer was full\n",
                (unsigned long long)st.dropped);
    if (pid) fprintf(stderr, "strace: Process %d detached\n", pid);
    if (out != stderr) fclose(out);
    if (child) {
        if (!child_done) waitpid(child, &child_status, 0);
        if (WIFEXITED(child_status)) return WEXITSTATUS(child_status);
        return 128 + WTERMSIG(child_status);
    }
    return 0;
}
