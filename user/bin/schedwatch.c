/* schedwatch - watch the scheduler decide, live, and measure what it did (OSTEP ch. 7-8).
 *
 *   schedwatch [-b] [-P POLICIES] [watch options] CMD [ARG...]
 *   schedwatch [-b] [watch options] -p PID | -a
 *
 * While CMD runs, one line per scheduling decision: a column per process ('####' = on
 * the CPU, '....' = ready, waiting in the ready queue, blank = blocked or not there), what
 * happened, and the ready queue after the decision:
 *
 *       ms | A    B    C    | what happened                              | ready queue
 *      0.0 | #### ....      | A runs (first time)                        | B
 *     10.2 | .... ####      | B runs; A: time slice over                 | A
 *
 * At the end a Gantt chart (one row per process, one column per few ms, as in OSTEP's
 * figures) and per-process totals: CPU time, time spent waiting in the ready queue,
 * how many times it was scheduled, and the response and turnaround times
 * (response = first run - arrival, turnaround = completion - arrival; OSTEP 7.2, 7.6).
 * Times are on the "scheduler's clock": milliseconds since schedwatch started, with the
 * time the system was held (slow motion, steps) taken out.
 *
 *   -b             batch: no live lines, only the chart and the totals (tests, handouts)
 *   -P LIST        root: run CMD once under each policy in LIST (e.g. fifo,rr,mlfq),
 *                  switching the policy at run time (k36_trace_ctl K36TR_SETSCHED), and
 *                  print the totals of each run; the old policy is restored at the end
 *   -w COLS        width of the chart (default 64 columns)
 * and the common options of the viewers (watch.h): -p, -a, -s MS, -S, -o FILE, -d SEC,
 * -K, -v. In step mode (-S, or s / SPACE while running) each step is one scheduling
 * decision.
 *
 * The lab 4 tools workload and schedviz are separate and unchanged; schedwatch can watch
 * them too: `schedwatch workload A:100 B:10 C:10`. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include <k36_trace.h>
#include "tracefmt_sched.h"
#include "watch.h"

#define MAXP 64                  /* processes tracked */
#define MAXCOLS 8                /* live columns */
#define MAXSEGS 20000

struct pinfo {
    int pid, member;
    char name[K36TR_COMM_LEN + 1];
    char letter;
    int col;                     /* live column, -1 none */
    int state;                   /* 0 unknown, 1 ready, 2 running, 3 blocked, 4 exited */
    int64_t arrive, first, done; /* ms on the scheduler clock, -1 unknown */
    uint64_t ready_since, run_since, waited_ns;
    uint64_t cpu_ms;             /* from the kernel's accounting (STOP, EXIT events) */
    int runs;
    int forked;                  /* it started other members: a launcher, not a job */
};

static struct pinfo procs[MAXP];
static int nprocs, ncols, batch, width = 64, rows_since_header;
static int colpid[MAXCOLS];
static struct { uint64_t start, end; int pid; } segs[MAXSEGS];
static int nsegs;
static int root_pid;             /* CMD or -p: members are it and its descendants */
static int all_members;          /* -a */
static char last_policy[9];
static char why_prev[96];        /* why the previous process stopped */
static uint64_t now_ns;

static struct pinfo *find(int pid, int create) {
    for (int i = 0; i < nprocs; i++) if (procs[i].pid == pid) return &procs[i];
    if (!create || nprocs == MAXP || pid <= 0) return NULL;
    struct pinfo *p = &procs[nprocs++];
    memset(p, 0, sizeof *p);
    p->pid = pid;
    p->col = -1;
    p->arrive = p->first = p->done = -1;
    snprintf(p->name, sizeof p->name, "%s", watch_comm(pid));
    return p;
}

static void make_member(struct pinfo *p) {
    if (p->member) return;
    p->member = 1;
    static char next = 'A';
    p->letter = next <= 'Z' ? next++ : next <= 'z' ? next++ : '?';
    if (next == 'Z' + 1) next = 'a';
    if (ncols < MAXCOLS) { p->col = ncols; colpid[ncols++] = p->pid; rows_since_header = 1000; }
}

static int64_t ms_of(uint64_t ns) { return (int64_t)(ns / 1000000ULL); }

static void set_name(struct pinfo *p, const char *comm) {
    if (comm && comm[0]) { memcpy(p->name, comm, K36TR_COMM_LEN); p->name[K36TR_COMM_LEN] = 0; }
}

/* ---- live lines ---------------------------------------------------------------------- */

/* What a member is called in the columns and the chart: its name if that is short and no
 * other member has it ("A", "hog1", "editor"), else its pid. */
static const char *tag(struct pinfo *p) {
    static char b[8][8];
    static int k;
    k = (k + 1) % 8;
    int unique = strlen(p->name) <= 6 && p->name[0];
    for (int i = 0; unique && i < nprocs; i++)
        if (procs[i].member && &procs[i] != p && !strcmp(procs[i].name, p->name)) unique = 0;
    if (unique) snprintf(b[k], sizeof b[k], "%s", p->name);
    else snprintf(b[k], sizeof b[k], "%d", p->pid);
    return b[k];
}

static const char *label(int pid) {
    static char b[4][40];
    static int k;
    k = (k + 1) % 4;
    struct pinfo *p = find(pid, 0);
    if (pid == 0) snprintf(b[k], sizeof b[k], "idle");
    else if (p && p->member) snprintf(b[k], sizeof b[k], "%s", tag(p));
    else snprintf(b[k], sizeof b[k], "%d(%s)", pid, watch_comm(pid));
    return b[k];
}

static void header(void) {
    watch_printf("\n%8s |", "ms");
    for (int c = 0; c < ncols; c++) watch_printf(" %-6.6s", tag(find(colpid[c], 0)));
    watch_printf(" | %-44s | ready queue\n", "what happened");
    for (int c = 0; c < ncols; c++) {
        struct pinfo *p = find(colpid[c], 0);
        if (strcmp(tag(p), p->name)) watch_printf("%10s %s = pid %d (%s)\n", "", tag(p), p->pid, p->name);
        else watch_printf("%10s %s = pid %d\n", "", tag(p), p->pid);
    }
    rows_since_header = 0;
}

static void live_line(const char *what, const struct k36_trace_event *run) {
    if (batch) return;
    if (rows_since_header >= 40) header();
    rows_since_header++;
    uint64_t ms10 = now_ns / 100000ULL;
    watch_printf("%6llu.%llu |", (unsigned long long)(ms10 / 10), (unsigned long long)(ms10 % 10));
    for (int c = 0; c < ncols; c++) {
        struct pinfo *p = find(colpid[c], 0);
        watch_printf(" %s", p->state == 2 ? "######" : p->state == 1 ? "......" : "      ");
    }
    watch_printf(" | %-44.44s |", what);
    if (run) {
        if (!run->u.run.nready) watch_printf(" (empty)");
        for (int i = 0; i < run->u.run.nlisted; i++) watch_printf(" %s", label(run->u.run.ready[i]));
        if (run->u.run.nready > run->u.run.nlisted) watch_printf(" ...");
    }
    watch_printf("\n");
}

/* ---- events ------------------------------------------------------------------------- */

static void end_segment(uint64_t t) {
    if (nsegs && segs[nsegs - 1].end == 0) segs[nsegs - 1].end = t ? t : 1;
}

static int on_event(const struct k36_trace_event *e, void *arg) {
    (void)arg;
    now_ns = watch_time_ns(e);
    if (root_pid < 0 && watch_cmd_pid()) root_pid = watch_cmd_pid();
    struct pinfo *p = NULL;
    char what[128];
    switch (e->kind) {
    case K36TR_EV_PROC_FORK: {
        struct pinfo *par = find(e->pid, 1);
        struct pinfo *c = find(e->u.fork.child_pid, 1);
        if (!par || !c) break;
        set_name(c, e->comm);
        if (par->pid == root_pid || all_members) make_member(par);
        if (par->member) { make_member(c); par->forked = 1; }
        c->arrive = ms_of(now_ns);
        break;
    }
    case K36TR_EV_PROC_EXEC:
        if ((p = find(e->pid, 1))) {
            set_name(p, e->comm);
            if (p->col >= 0) rows_since_header = 1000;     /* its column's name changed */
        }
        break;
    case K36TR_EV_SCHED_READY:
        if (!(p = find(e->pid, 1))) break;
        if (p->pid == root_pid || all_members) make_member(p);
        if (p->arrive < 0) p->arrive = ms_of(now_ns);
        p->state = 1;
        p->ready_since = now_ns;
        break;
    case K36TR_EV_SCHED_STOP: {
        if (!(p = find(e->pid, 1))) break;
        if (p->pid == root_pid || all_members) make_member(p);
        if (p->state == 2) end_segment(now_ns);
        p->cpu_ms = e->u.stop.cpu_ms;
        if (p->arrive < 0) p->arrive = 0;
        switch (e->u.stop.why) {
        case K36TR_STOP_PREEMPT:
            p->state = 1;
            p->ready_since = now_ns;
            snprintf(why_prev, sizeof why_prev, "%s: %s", label(p->pid),
                     e->u.stop.flags & K36TR_STOPF_HIGHER ? "preempted (higher priority)" : "time slice over");
            break;
        case K36TR_STOP_YIELD:
            p->state = 1;
            p->ready_since = now_ns;
            snprintf(why_prev, sizeof why_prev, "%s: yielded", label(p->pid));
            break;
        case K36TR_STOP_BLOCK:
            p->state = 3;
            snprintf(why_prev, sizeof why_prev, "%s: waits for %s", label(p->pid),
                     tfs_wait_what(e->u.stop.waited));
            break;
        case K36TR_STOP_EXIT:
            p->state = 4;
            p->done = ms_of(now_ns);
            snprintf(why_prev, sizeof why_prev, "%s: exited", label(p->pid));
            break;
        }
        break;
    }
    case K36TR_EV_PROC_EXIT:
        if ((p = find(e->pid, 1))) {
            p->cpu_ms = e->u.pexit.cpu_ms;
            if (p->done < 0) p->done = ms_of(now_ns);
        }
        break;
    case K36TR_EV_SCHED_PRIO:
        if ((p = find(e->pid, 0)) && p->member) {
            snprintf(what, sizeof what, "%s: %s level %d -> %d", label(p->pid),
                     e->u.prio.why == K36TR_PRIO_BOOST ? "boost," : "demoted,", e->u.prio.old_level,
                     e->u.prio.new_level);
            live_line(what, NULL);
        }
        break;
    case K36TR_EV_SCHED_RUN: {
        memcpy(last_policy, e->u.run.policy, 8);
        for (int i = 0; i < nprocs; i++)          /* whoever was running is not any more */
            if (procs[i].state == 2 && procs[i].pid != e->pid) { procs[i].state = 1; procs[i].ready_since = now_ns; }
        end_segment(now_ns);
        if (nsegs < MAXSEGS) { segs[nsegs].start = now_ns; segs[nsegs].end = 0; segs[nsegs].pid = e->pid; nsegs++; }
        if (e->pid == 0) {
            snprintf(what, sizeof what, "idle: nothing is ready%s%s", why_prev[0] ? "; " : "", why_prev);
            why_prev[0] = 0;
            live_line(what, e);
            break;
        }
        if (!(p = find(e->pid, 1))) break;
        set_name(p, e->comm);
        if (p->pid == root_pid || all_members) make_member(p);
        if (p->state == 1 && p->ready_since) p->waited_ns += now_ns - p->ready_since;
        else if (p->state != 1 && e->u.run.wait_ns) p->waited_ns += e->u.run.wait_ns;
        p->runs++;
        if (p->first < 0) p->first = ms_of(now_ns);
        if (p->arrive < 0) p->arrive = p->first;
        p->state = 2;
        p->run_since = now_ns;
        snprintf(what, sizeof what, "%s runs%s%s%s", label(p->pid),
                 e->u.run.flags & K36TR_RUNF_FIRST ? " (first time)" : "", why_prev[0] ? "; " : "", why_prev);
        why_prev[0] = 0;
        live_line(what, e);
        break;
    }
    }
    return 0;
}

/* ---- the chart and the totals ------------------------------------------------------- */

/* The character for p in the chart's cpu row: the first letter of its tag, unless another
 * member's tag starts with it too; then its letter (A, B, ...). */
static char cpuch(struct pinfo *p) {
    char c = tag(p)[0];
    for (int i = 0; i < nprocs; i++)
        if (procs[i].member && &procs[i] != p && tag(&procs[i])[0] == c) return p->letter;
    return c;
}

static void chart(void) {
    uint64_t end = 0;
    for (int i = 0; i < nsegs; i++) {
        if (!segs[i].end) segs[i].end = now_ns;
        if (segs[i].pid && segs[i].end > end) end = segs[i].end;
    }
    int64_t total = ms_of(end) + 1;
    static const long steps[] = { 1, 2, 5, 10, 20, 25, 50, 100, 200, 250, 500, 1000, 2000, 5000, 10000 };
    long scale = 10000;
    for (unsigned i = 0; i < sizeof steps / sizeof steps[0]; i++)
        if (total / steps[i] < width) { scale = steps[i]; break; }
    int cols = (int)((total + scale - 1) / scale);
    if (cols < 1) cols = 1;
    if (cols > 200) cols = 200;
    static uint64_t ran[MAXP + 2][200];       /* ns each process (idle, other) ran per column */
    memset(ran, 0, sizeof ran);
    uint64_t colns = (uint64_t)scale * 1000000ULL;
    for (int i = 0; i < nsegs; i++) {
        struct pinfo *p = find(segs[i].pid, 0);
        int row = segs[i].pid == 0 ? MAXP : (p && p->member) ? (int)(p - procs) : MAXP + 1;
        for (uint64_t t = segs[i].start; t < segs[i].end;) {
            uint64_t c = t / colns, cend = (c + 1) * colns;
            uint64_t stop = cend < segs[i].end ? cend : segs[i].end;
            if (c < (uint64_t)cols) ran[row][c] += stop - t;
            t = stop;
        }
    }
    watch_printf("\nGantt chart (1 column = %ld ms; # ran most of it, + ran part of it)\n", scale);
    watch_printf("%-14s", "ms");
    for (int c = 0; c < cols; c += 10) watch_printf("%-10ld", c * scale);
    watch_printf("\n");
    for (int i = 0; i < nprocs; i++) {
        struct pinfo *p = &procs[i];
        if (!p->member) continue;
        char lab[20];
        snprintf(lab, sizeof lab, "%c %s %d", cpuch(p), tag(p), p->pid);
        watch_printf("%-14.14s", lab);
        for (int c = 0; c < cols; c++)
            watch_printf("%c", ran[i][c] * 2 >= colns ? '#' : ran[i][c] ? '+' : ' ');
        watch_printf("\n");
    }
    watch_printf("%-14s", "cpu");
    for (int c = 0; c < cols; c++) {
        int best = -1;
        uint64_t most = 0;
        for (int r = 0; r < MAXP + 2; r++)
            if (ran[r][c] > most) { most = ran[r][c]; best = r; }
        watch_printf("%c", best < 0 ? ' ' : best == MAXP ? '.' : best == MAXP + 1 ? '-' : cpuch(&procs[best]));
    }
    watch_printf("\n%14s(. idle, - other processes)\n", "");
}

static void totals(void) {
    char pol[9];
    memcpy(pol, last_policy, 8);
    pol[8] = 0;
    watch_printf("\nper process (ms on the scheduler's clock; policy %s)\n", pol[0] ? pol : "?");
    watch_printf("%-6s %-5s %-12s %6s %6s %6s %5s %7s %5s %9s %11s\n", "", "pid", "name", "arrive", "first",
                 "done", "cpu", "waited", "runs", "response", "turnaround");
    int n = 0;
    int64_t rsum = 0, tsum = 0;
    int nr = 0, nt = 0;
    for (int i = 0; i < nprocs; i++) {
        struct pinfo *p = &procs[i];
        if (!p->member) continue;
        char a[16] = "-", f[16] = "-", d[16] = "-", r[16] = "-", t[16] = "-";
        if (p->arrive >= 0) snprintf(a, sizeof a, "%lld", (long long)p->arrive);
        if (p->first >= 0) snprintf(f, sizeof f, "%lld", (long long)p->first);
        if (p->done >= 0) snprintf(d, sizeof d, "%lld", (long long)p->done);
        if (p->first >= 0 && p->arrive >= 0) {
            snprintf(r, sizeof r, "%lld%s", (long long)(p->first - p->arrive), p->forked ? "*" : "");
            if (!p->forked) { rsum += p->first - p->arrive; nr++; }
        }
        if (p->done >= 0 && p->arrive >= 0) {
            snprintf(t, sizeof t, "%lld%s", (long long)(p->done - p->arrive), p->forked ? "*" : "");
            if (!p->forked) { tsum += p->done - p->arrive; nt++; }
        }
        if (!p->forked) n++;
        watch_printf("%-6.6s %-5d %-12.12s %6s %6s %6s %5llu %7llu %5d %9s %11s\n", tag(p), p->pid, p->name, a, f,
                     d, (unsigned long long)p->cpu_ms, (unsigned long long)(p->waited_ns / 1000000ULL), p->runs,
                     r, t);
    }
    if (nr || nt)
        watch_printf("average response %lld ms, average turnaround %lld ms (%d jobs; * = a process that "
                     "started the others, not counted)\n",
                     nr ? (long long)(rsum / nr) : 0, nt ? (long long)(tsum / nt) : 0, n);
}

/* ---- -P: the same command under several policies ----------------------------------- */

static int run_policies(char *list, int argc, char **argv) {
    struct k36_trace_pace_status st;
    memset(&st, 0, sizeof st);
    k36_trace_ctl(K36TR_PACE_STATUS, &st, 0);
    char old[9];
    memcpy(old, st.policy, 8);
    old[8] = 0;
    /* the same arguments without -P LIST, plus -b */
    char **av = calloc((size_t)argc + 2, sizeof *av);
    int n = 0;
    av[n++] = argv[0];
    av[n++] = "-b";
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-P")) { i++; continue; }
        if (!strncmp(argv[i], "-P", 2)) continue;
        av[n++] = argv[i];
    }
    av[n] = NULL;
    int status = 0;
    for (char *save, *pol = strtok_r(list, ",", &save); pol; pol = strtok_r(NULL, ",", &save)) {
        if (k36_trace_ctl(K36TR_SETSCHED, pol, 0) < 0) {
            fprintf(stderr, "schedwatch: cannot switch to policy %s: %s\n", pol,
                    errno == EPERM ? "only root may switch the policy" : strerror(errno));
            status = 1;
            break;
        }
        printf("\n======== policy %s ========\n", pol);
        fflush(stdout);
        pid_t c = fork();
        if (c == 0) {
            if (strchr(argv[0], '/')) execv(argv[0], av);
            execvp("schedwatch", av);
            _exit(127);
        }
        int ws;
        waitpid(c, &ws, 0);
    }
    if (old[0]) k36_trace_ctl(K36TR_SETSCHED, old, 0);
    printf("\n(policy %s restored)\n", old[0] ? old : "?");
    return status;
}

static int own_opt(int c, const char *arg, void *ctx) {
    (void)ctx;
    if (c == 'b') { batch = 1; return 0; }
    if (c == 'w') { width = atoi(arg); return width >= 10 && width <= 200 ? 0 : -1; }
    if (c == 'P') return 0;                    /* handled in main */
    return -1;
}

static void usage(void) {
    fprintf(stderr, "usage: schedwatch [-b] [-P POLICIES] [-w COLS] [options] CMD [ARG...] | -p PID | -a\n"
                    "  -b         batch: only the chart and the totals at the end\n"
                    "  -P LIST    (root) run CMD under each policy, e.g. -P fifo,rr,mlfq\n"
                    "  -w COLS    chart width (default 64)\n");
    watch_usage();
    exit(2);
}

int main(int argc, char **argv) {
    for (int i = 1; i < argc && argv[i][0] == '-'; i++) {
        if (!strcmp(argv[i], "-P") && i + 1 < argc) return run_policies(argv[i + 1], argc, argv);
        if (!strncmp(argv[i], "-P", 2) && argv[i][2]) return run_policies(argv[i] + 2, argc, argv);
        if (strchr("psodw", argv[i][1]) && !argv[i][2]) i++;     /* skip an option's value */
    }
    struct watch_opts o;
    watch_init(&o, "schedwatch", K36TR_M_SCHED | K36TR_M_PROC);
    o.pace_kinds = 1ULL << K36TR_EV_SCHED_RUN;     /* a step = one scheduling decision */
    if (watch_getopt(&o, argc, argv, "bw:P:", own_opt, NULL) < 0) usage();
    all_members = o.system;
    tracefmt_sched_set_namer(watch_comm);
    tracefmt_sched_set_starter(watch_cmd_pid);
    if (o.pid) root_pid = o.pid;
    o.quiet = batch;
    if (o.cmd) root_pid = -1;      /* known after the fork: watch_cmd_pid() */
    int r = watch_run(&o, on_event, NULL);
    chart();
    totals();
    watch_flush();
    return r;
}
