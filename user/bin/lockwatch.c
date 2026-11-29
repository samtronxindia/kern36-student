/* lockwatch - watch locks, condition variables and pipes while a program runs.
 *
 *   lockwatch [-v] [-q] [-d SECONDS] CMD [ARG...]     run CMD and watch it (and its children)
 *   lockwatch [-v] [-q] [-d SECONDS] -p PID           a running process of yours
 *   sudo lockwatch [-v] [-q] [-d SECONDS] -a [CMD...] the whole system (root), until CMD ends
 *
 * One line per event, in plain language:
 *   [   3.120450] cat(14)      takes lock "pipe 3 lock"
 *   [   3.120461] cat(14)      sleeps on "pipe 3 not_empty" until somebody signals it ...
 *   [   3.121002] sh(12)       must WAIT for lock "pipe 3 lock": it is held by cat(14) (1 waiting)
 * At the end a summary: per lock the acquisitions, how many had to wait and the longest wait;
 * per condition variable the sleeps, signals and wake-ups; per pipe how often a reader or
 * writer blocked. By default the lines that matter are shown: contention, sleeping and
 * waking, blocked pipe calls; -v adds every uncontended take and release. The kernel's locks are the mutexes and condition variables of kernel/sched
 * (OSTEP chapters 28-30); in kern36 every pipe is a bounded buffer with one lock and two
 * condition variables, so pipe traffic is where they show. -q prints only the summary.
 *
 * Pipe events (blocked writer, blocked reader, end of file, EPIPE) are part of lockwatch: a
 * separate pipewatch would show nothing more (strace shows the read and write calls). */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <k36_trace.h>
#include "watch.h"
#include "tracefmt_iosync.h"

#define KR(a, b) ((~0ULL >> (63 - (b))) & ~((1ULL << (a)) - 1))   /* kinds a to b */
static int verbose, quiet;

struct lock {
    uint64_t addr; int is_cv; char name[32];
    unsigned long acq, contended;                 /* locks: taken; had to wait */
    unsigned long sleeps, signals, broadcasts, wakes; /* condition variables */
    uint64_t longest;                             /* longest wait / sleep, ns */
};
struct pipeinfo { uint64_t id; unsigned long rblocks, wblocks, eof, epipe; uint64_t longest; };
struct pidname { int pid; char comm[16]; };

#define MAXOBJ 128
static struct lock locks[MAXOBJ];
static int nlocks;
static struct pipeinfo pipes[MAXOBJ];
static int npipes;
static struct pidname pids[256];
static int npids;

static const char *pid_name(int pid) {
    for (int i = 0; i < npids; i++) if (pids[i].pid == pid) return pids[i].comm;
    return NULL;
}

static void remember(const struct k36_trace_event *e) {
    if (!e->pid || pid_name(e->pid)) return;
    if (npids < 256) {
        pids[npids].pid = e->pid;
        snprintf(pids[npids].comm, sizeof pids[npids].comm, "%.15s", e->comm);
        npids++;
    }
}

static struct lock *find_lock(const struct k36_trace_event *e, int is_cv) {
    for (int i = 0; i < nlocks; i++) if (locks[i].addr == e->u.sync.obj) return &locks[i];
    if (nlocks == MAXOBJ) return &locks[MAXOBJ - 1];
    struct lock *l = &locks[nlocks++];
    memset(l, 0, sizeof *l);
    l->addr = e->u.sync.obj;
    l->is_cv = is_cv;
    if (e->u.sync.name[0]) snprintf(l->name, sizeof l->name, "%s", e->u.sync.name);
    else snprintf(l->name, sizeof l->name, "%s %#llx", is_cv ? "condvar" : "lock", (unsigned long long)l->addr);
    return l;
}

static struct pipeinfo *find_pipe(uint64_t id) {
    for (int i = 0; i < npipes; i++) if (pipes[i].id == id) return &pipes[i];
    if (npipes == MAXOBJ) return &pipes[MAXOBJ - 1];
    memset(&pipes[npipes], 0, sizeof pipes[0]);
    pipes[npipes].id = id;
    return &pipes[npipes++];
}

static void handle(const struct k36_trace_event *e) {
    remember(e);
    struct lock *l;
    switch (e->kind) {
    case K36TR_EV_LOCK_ACQUIRE: l = find_lock(e, 0); l->acq++; break;
    case K36TR_EV_LOCK_WAIT: l = find_lock(e, 0); l->contended++; break;
    case K36TR_EV_LOCK_HANDOFF:
        l = find_lock(e, 0);
        l->acq++;
        if (e->u.sync.wait_ns > l->longest) l->longest = e->u.sync.wait_ns;
        break;
    case K36TR_EV_LOCK_RELEASE: find_lock(e, 0); break;
    case K36TR_EV_CV_WAIT: l = find_lock(e, 1); l->sleeps++; break;
    case K36TR_EV_CV_WAKE:
        l = find_lock(e, 1);
        l->wakes++;
        if (e->u.sync.wait_ns > l->longest) l->longest = e->u.sync.wait_ns;
        break;
    case K36TR_EV_CV_SIGNAL: l = find_lock(e, 1); l->signals++; break;
    case K36TR_EV_CV_BROADCAST: l = find_lock(e, 1); l->broadcasts++; break;
    case K36TR_EV_PIPE_BLOCK: {
        struct pipeinfo *p = find_pipe(e->u.pipe.pipe_id);
        if (e->u.pipe.side == K36TR_PIPE_WRITER) p->wblocks++; else p->rblocks++;
        break;
    }
    case K36TR_EV_PIPE_WAKE: {
        struct pipeinfo *p = find_pipe(e->u.pipe.pipe_id);
        if (e->u.pipe.wait_ns > p->longest) p->longest = e->u.pipe.wait_ns;
        break;
    }
    case K36TR_EV_PIPE_EOF: find_pipe(e->u.pipe.pipe_id)->eof++; break;
    case K36TR_EV_PIPE_EPIPE: find_pipe(e->u.pipe.pipe_id)->epipe++; break;
    default: return;
    }
    if (quiet) return;
    /* Every pipe read and write takes and releases a lock: that is only shown with -v, or
     * when it matters (somebody was waiting). Wake-ups of nobody are noise too. */
    if (!verbose) {
        if (e->kind == K36TR_EV_LOCK_ACQUIRE) return;
        if (e->kind == K36TR_EV_LOCK_RELEASE && !e->u.sync.other_pid) return;
        if ((e->kind == K36TR_EV_CV_SIGNAL || e->kind == K36TR_EV_CV_BROADCAST) && !e->u.sync.nwoken) return;
    }
    char line[400];
    if (!tracefmt_iosync(e, line, sizeof line, verbose)) return;
    uint64_t t = watch_time_ns(e);       /* holds (slow motion, steps) taken out */
    watch_printf("[%5lu.%06lu] %s\n", (unsigned long)(t / 1000000000),
           (unsigned long)(t / 1000 % 1000000), line);
}

static int on_event(const struct k36_trace_event *e, void *arg) {
    (void)arg;
    handle(e);
    return 0;
}

static void summary(void) {
    char d[32];
    int any = 0;
    watch_printf("\n== lockwatch summary ==\n");
    for (int pass = 0; pass < 2; pass++) {
        int head = 0;
        for (int i = 0; i < nlocks; i++) {
            struct lock *l = &locks[i];
            if (l->is_cv != pass) continue;
            if (!head++) {
                if (!pass) watch_printf("%-24s %12s %10s %14s\n", "lock", "acquisitions", "had to wait", "longest wait");
                else watch_printf("%-24s %7s %8s %11s %7s %14s\n", "condition variable", "sleeps", "signals",
                            "broadcasts", "wakes", "longest sleep");
            }
            any = 1;
            tfio_duration(d, sizeof d, l->longest);
            if (!pass) watch_printf("%-24s %12lu %10lu %14s\n", l->name, l->acq, l->contended, l->longest ? d : "-");
            else watch_printf("%-24s %7lu %8lu %11lu %7lu %14s\n", l->name, l->sleeps, l->signals, l->broadcasts,
                        l->wakes, l->longest ? d : "-");
        }
        if (head) watch_printf("\n");
    }
    if (npipes) {
        any = 1;
        watch_printf("%-10s %14s %14s %5s %6s %14s\n", "pipe", "reader blocked", "writer blocked", "EOF", "EPIPE",
               "longest block");
        for (int i = 0; i < npipes; i++) {
            tfio_duration(d, sizeof d, pipes[i].longest);
            watch_printf("pipe %-5llu %14lu %14lu %5lu %6lu %14s\n", (unsigned long long)pipes[i].id,
                   pipes[i].rblocks, pipes[i].wblocks, pipes[i].eof, pipes[i].epipe,
                   pipes[i].longest ? d : "-");
        }
    }
    if (!any) watch_printf("no lock, condition variable or pipe activity was seen\n");
}

static int own_opt(int c, const char *arg, void *ctx) {
    (void)arg; (void)ctx;
    if (c == 'q') { quiet = 1; return 0; }
    return -1;
}

static void usage(void) {
    fprintf(stderr, "usage: lockwatch [-v] [-q] [-s MS] [-S] [-o FILE] [-d SECONDS] [-p PID | -a [CMD...] | CMD [ARG...]]\n"
                    "  -v every take and release  -q summary only  -a whole system (root)\n");
    watch_usage();
    exit(2);
}

int main(int argc, char **argv) {
    struct watch_opts o;
    watch_init(&o, "lockwatch", K36TR_M_SYNC | K36TR_M_EXIT);
    o.system_cmd_ok = 1;                       /* -a CMD: the whole system while CMD runs */
    if (watch_getopt(&o, argc, argv, "q", own_opt, NULL) < 0) usage();
    verbose = o.verbose;
    /* Pace what is shown: without -v the uncontended takes and releases are not, so they do
     * not hold the system either (kinds 49, 50, 52, 53 and the pipe events 56-59). */
    o.pace_kinds = verbose ? KR(48, 59) : (1ULL << 49) | (1ULL << 50) | (1ULL << 52) | (1ULL << 53) | KR(56, 59);
    tracefmt_iosync_namer(pid_name);
    int rc = watch_run(&o, on_event, NULL);
    if (o.cmd || !rc) summary();          /* (not after a session that could not start) */
    return rc;
}
