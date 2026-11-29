/* procwatch - the process tree, redrawn as fork, exec, exit, wait and orphans happen.
 *
 *   procwatch [-b] [watch options] CMD [ARG...] | -p PID | -a
 *
 * After every change it prints what happened and the tree below it:
 *
 *   [  0.004] pid 31 (proc-zombie) calls fork: new child pid 32
 *     31 proc-zombie      running
 *     `- 32 proc-zombie   ready
 *   [  0.006] pid 32 (proc-zombie) exited with 3; it is a zombie until ...
 *     31 proc-zombie      blocked: a timer (sleeping)
 *     `- 32 proc-zombie   ZOMBIE (exited with 3): waits for its parent to call wait
 *
 * States: running (on the CPU), ready (waiting for the CPU), blocked (and on what),
 * ZOMBIE (exited, not yet collected by wait), and "adopted" for orphans that init (pid 1)
 * took over. With CMD or -p the tree starts at that process; orphans are shown under
 * "1 init". -a starts from the whole process list (root).
 *   -b    batch: only the event lines, and the tree once at the end
 * and the common options of the viewers (watch.h): -s MS, -S, -o FILE, -d SEC, -K, -v.
 * In step mode (-S) each step is one process event (fork, exec, exit, wait, orphan). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <k36.h>
#include <k36_trace.h>
#include "tracefmt.h"
#include "tracefmt_sched.h"
#include "watch.h"

#define MAXN 512

enum { S_NONE, S_RUN, S_READY, S_BLOCKED, S_ZOMBIE, S_GONE };

struct node {
    int pid, ppid, state, status, waited, adopted, live;
    char name[K36TR_COMM_LEN + 1];
};

static struct node nodes[MAXN];
static int nn, batch, root_pid, all;

static struct node *get(int pid, int create) {
    for (int i = 0; i < nn; i++) if (nodes[i].pid == pid && nodes[i].live) return &nodes[i];
    if (!create || pid <= 0) return NULL;
    struct node *n = NULL;
    for (int i = 0; i < nn; i++) if (!nodes[i].live) { n = &nodes[i]; break; }
    if (!n) { if (nn == MAXN) return NULL; n = &nodes[nn++]; }
    memset(n, 0, sizeof *n);
    n->pid = pid;
    n->live = 1;
    n->state = S_READY;
    snprintf(n->name, sizeof n->name, "%s", watch_comm(pid));
    return n;
}

static void set_name(struct node *n, const char *c) {
    if (c && c[0]) { memcpy(n->name, c, K36TR_COMM_LEN); n->name[K36TR_COMM_LEN] = 0; }
}

static int in_tree(int pid) {
    if (all) return 1;
    for (int depth = 0; pid > 0 && depth < 64; depth++) {
        if (pid == root_pid) return 1;
        struct node *n = get(pid, 0);
        if (!n) return 0;
        if (n->adopted) return 1;
        pid = n->ppid;
    }
    return 0;
}

static const char *state_text(const struct node *n, char *buf, size_t cap) {
    switch (n->state) {
    case S_RUN: return "running";
    case S_READY: return "ready";
    case S_BLOCKED: snprintf(buf, cap, "blocked: %s", tfs_wait_what(n->waited)); return buf;
    case S_ZOMBIE: {
        char st[48];
        tf_wait_status(st, sizeof st, n->status);
        snprintf(buf, cap, "ZOMBIE (%s): waits for its parent to call wait", st);
        return buf;
    }
    }
    return "";
}

static void draw(int pid, int depth, int last, char *prefix) {
    struct node *n = get(pid, 0);
    if (!n) return;
    char line[160], st[96];
    snprintf(line, sizeof line, "%s%s%d %s", prefix, depth ? (last ? "`- " : "|- ") : "", n->pid, n->name);
    watch_printf("  %-34s %s%s\n", line, state_text(n, st, sizeof st), n->adopted ? " (orphan, adopted by init)" : "");
    char sub[128];
    snprintf(sub, sizeof sub, "%s%s", prefix, depth ? (last ? "   " : "|  ") : "");
    int kids[MAXN], nk = 0;
    for (int i = 0; i < nn; i++)
        if (nodes[i].live && nodes[i].ppid == pid && nodes[i].pid != pid && nk < MAXN) kids[nk++] = nodes[i].pid;
    for (int k = 0; k < nk; k++)
        if (depth < 12) draw(kids[k], depth + 1, k == nk - 1, sub);
}

static void tree(void) {
    char p[2] = "";
    int any = 0;
    for (int i = 0; i < nn; i++) any |= nodes[i].live && (all || in_tree(nodes[i].pid));
    if (!any) { watch_printf("  (no processes left)\n"); return; }
    if (all) {
        for (int i = 0; i < nn; i++)
            if (nodes[i].live && (nodes[i].ppid == 0 || !get(nodes[i].ppid, 0))) draw(nodes[i].pid, 0, 1, p);
        return;
    }
    draw(root_pid, 0, 1, p);
    int orphans = 0;
    for (int i = 0; i < nn; i++) if (nodes[i].live && nodes[i].adopted && nodes[i].ppid == 1) orphans = 1;
    if (orphans) {
        watch_printf("  %-34s %s\n", "1 init", "(adopts orphans)");
        for (int i = 0; i < nn; i++)
            if (nodes[i].live && nodes[i].adopted && nodes[i].ppid == 1) draw(nodes[i].pid, 1, 1, p);
    }
}

static int on_event(const struct k36_trace_event *e, void *arg) {
    (void)arg;
    if (root_pid < 0 && watch_cmd_pid()) {
        root_pid = watch_cmd_pid();
        struct node *r = get(root_pid, 1);
        if (r) { r->ppid = getpid(); r->state = S_RUN; }
    }
    struct node *n;
    int changed = 0;
    switch (e->kind) {
    case K36TR_EV_SCHED_RUN:
        for (int i = 0; i < nn; i++) if (nodes[i].state == S_RUN) nodes[i].state = S_READY;
        if ((n = get(e->pid, 0)) && n->state != S_ZOMBIE) n->state = S_RUN;
        return 0;
    case K36TR_EV_SCHED_READY:
        if ((n = get(e->pid, 0)) && n->state != S_ZOMBIE) n->state = S_READY;
        return 0;
    case K36TR_EV_SCHED_STOP:
        if ((n = get(e->pid, 0)) && n->state != S_ZOMBIE) {
            if (e->u.stop.why == K36TR_STOP_BLOCK) { n->state = S_BLOCKED; n->waited = e->u.stop.waited; }
            else if (e->u.stop.why != K36TR_STOP_EXIT) n->state = S_READY;
        }
        return 0;
    case K36TR_EV_PROC_FORK: {
        struct node *par = get(e->pid, 1);
        if (par) set_name(par, e->comm);
        if (!(n = get(e->u.fork.child_pid, 1))) break;
        n->ppid = e->pid;
        set_name(n, e->comm);
        n->state = S_READY;
        changed = 1;
        break;
    }
    case K36TR_EV_PROC_EXEC:
        if ((n = get(e->pid, 1))) { set_name(n, e->comm); changed = 1; }
        break;
    case K36TR_EV_PROC_EXIT:
        if ((n = get(e->pid, 1))) {
            n->status = e->u.pexit.status;
            if (e->u.pexit.autoreap) n->live = 0;
            else n->state = S_ZOMBIE;
            changed = 1;
        }
        break;
    case K36TR_EV_PROC_REAP:
        if ((n = get(e->u.reap.child_pid, 0))) { n->live = 0; changed = 1; }
        break;
    case K36TR_EV_PROC_ORPHAN:
        if ((n = get(e->pid, 1))) {
            n->ppid = e->u.orphan.new_ppid;
            n->adopted = 1;
            changed = 1;
        }
        break;
    case K36TR_EV_PROC_SIGNAL: case K36TR_EV_PROC_SIGACT:
        changed = 2;                       /* a line, but the tree did not change */
        break;
    default:
        return 0;
    }
    if (!changed || (!in_tree(e->pid) && !(e->kind == K36TR_EV_PROC_REAP))) return 0;
    char line[512];
    if (!tracefmt_sched(e, line, sizeof line, 0)) return 0;
    uint64_t t = watch_time_ns(e);
    watch_printf("[%3llu.%03llu] %s\n", (unsigned long long)(t / 1000000000ULL),
                 (unsigned long long)(t / 1000000ULL % 1000), line);
    if (!batch && changed == 1) tree();
    return 0;
}

static int own_opt(int c, const char *arg, void *ctx) {
    (void)arg; (void)ctx;
    if (c == 'b') { batch = 1; return 0; }
    return -1;
}

static void usage(void) {
    fprintf(stderr, "usage: procwatch [-b] [options] CMD [ARG...] | -p PID | -a\n"
                    "  -b         batch: event lines only, the tree once at the end\n");
    watch_usage();
    exit(2);
}

int main(int argc, char **argv) {
    struct watch_opts o;
    watch_init(&o, "procwatch", K36TR_M_PROC | K36TR_M_SCHED);
    o.pace_kinds = (1ULL << K36TR_EV_PROC_FORK) | (1ULL << K36TR_EV_PROC_EXEC) |
                   (1ULL << K36TR_EV_PROC_EXIT) | (1ULL << K36TR_EV_PROC_REAP) |
                   (1ULL << K36TR_EV_PROC_ORPHAN);
    if (watch_getopt(&o, argc, argv, "b", own_opt, NULL) < 0) usage();
    tracefmt_sched_set_namer(watch_comm);
    tracefmt_sched_set_starter(watch_cmd_pid);
    all = o.system;
    root_pid = o.cmd ? -1 : o.pid;
    /* the starting picture: the process list (all of it with -a, or the -p process and
     * its children) */
    struct k36_procinfo pi;
    for (int i = 0; k36_procinfo(i, &pi) == 0; i++) {
        struct node *n = get(pi.pid, 1);
        if (!n) break;
        n->ppid = pi.ppid;
        snprintf(n->name, sizeof n->name, "%s", pi.name);
        n->state = pi.state == 'Z' ? S_ZOMBIE : pi.state == 'S' ? S_BLOCKED : S_READY;
        n->waited = -1;
    }
    if (!o.cmd) tree();
    int r = watch_run(&o, on_event, NULL);
    watch_printf("final tree:\n");
    tree();
    watch_flush();
    return r;
}
