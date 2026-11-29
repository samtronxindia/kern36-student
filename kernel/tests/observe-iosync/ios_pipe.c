/* ios_pipe: SYNC events of pipes, in order (run by run_ios_tests.py in kern36, as root).
 *   blocked-writer  a writer that fills the pipe: PIPE_BLOCK, CV_WAIT on "pipe N not_full",
 *                   the reader's CV_BROADCAST, PIPE_WAKE - in that order
 *   blocked-reader  a reader of an empty pipe blocks, the last writer closing gives EOF:
 *                   PIPE_BLOCK(reader) ... PIPE_EOF ... PIPE_WAKE with 0 bytes
 *   epipe           a write with no reader: PIPE_EPIPE
 *   lab6-lock       (system-wide) lab6test counter: a kernel thread waits for
 *                   "lab6_counter_lock" and gets it handed over */
#include <signal.h>
#include <sys/syscall.h>
#include "ioslib.h"

static int t_writer(void) {
    const char *t = "blocked-writer";
    if (start(K36TR_MODE_PROC, K36TR_M_SYNC | K36TR_M_EXIT, 0) < 0) { say(t, 0, "START failed"); return 1; }
    int p[2];
    if (pipe(p) < 0) { say(t, 0, "pipe"); return 1; }
    pid_t w = fork();
    if (w == 0) {
        k36_trace_ctl(K36TR_TRACEME, NULL, 0);
        close(p[0]);
        static char buf[4096];
        for (int i = 0; i < 6; i++) if (write(p[1], buf, sizeof buf) != (ssize_t)sizeof buf) _exit(1);
        _exit(0);
    }
    pid_t r = fork();
    if (r == 0) {
        k36_trace_ctl(K36TR_TRACEME, NULL, 0);
        close(p[1]);
        usleep(200000);                       /* slow reader: the writer blocks meanwhile */
        static char buf[4096];
        for (int i = 0; i < 6; i++) if (read(p[0], buf, sizeof buf) <= 0) _exit(1);
        _exit(0);
    }
    close(p[0]); close(p[1]);
    int a = reap(w), b = reap(r);
    stop();
    say(t, a == 0 && b == 0, "writer and reader finished");
    int ib = -1;
    for (int i = 0; i < nev; i++)
        if (ev[i].kind == K36TR_EV_PIPE_BLOCK && ev[i].pid == w && ev[i].u.pipe.side == K36TR_PIPE_WRITER) { ib = i; break; }
    say(t, ib >= 0, "PIPE_BLOCK by the writer (pipe full)");
    if (ib < 0) return 1;
    say(t, ev[ib].u.pipe.count + 4096 > ev[ib].u.pipe.size, "the pipe really had too little room");
    int iw = find(ib, K36TR_EV_CV_WAIT, w);
    say(t, iw > ib && !strncmp(ev[iw].u.sync.name, "pipe ", 5) && strstr(ev[iw].u.sync.name, "not_full"),
        "then CV_WAIT of the writer on 'pipe N not_full'");
    int ibc = iw < 0 ? -1 : find(iw, K36TR_EV_CV_BROADCAST, r);
    say(t, ibc > iw && ev[ibc].u.sync.obj == ev[iw].u.sync.obj && ev[ibc].u.sync.nwoken >= 1,
        "then the reader's CV_BROADCAST on the same condition variable wakes it");
    int iwk = ibc < 0 ? -1 : find(ibc, K36TR_EV_PIPE_WAKE, w);
    say(t, iwk > ibc && ev[iwk].u.pipe.result == 4096 && ev[iwk].u.pipe.wait_ns > 100000000ULL,
        "then PIPE_WAKE of the writer: 4096 bytes after more than 100 ms");
    int icw = iw < 0 ? -1 : find(iw, K36TR_EV_CV_WAKE, w);
    say(t, icw > ibc && ev[icw].u.sync.result == 0, "the writer's CV_WAKE follows the broadcast");
    return 0;
}

static int t_reader(void) {
    const char *t = "blocked-reader";
    if (start(K36TR_MODE_PROC, K36TR_M_SYNC | K36TR_M_EXIT, 0) < 0) { say(t, 0, "START failed"); return 1; }
    int p[2];
    if (pipe(p) < 0) { say(t, 0, "pipe"); return 1; }
    pid_t r = fork();
    if (r == 0) {
        k36_trace_ctl(K36TR_TRACEME, NULL, 0);
        close(p[1]);
        char c;
        long total = 0, n;
        while ((n = read(p[0], &c, 1)) > 0) total += n;
        _exit(n == 0 && total == 1 ? 0 : 1);
    }
    pid_t w = fork();
    if (w == 0) {
        k36_trace_ctl(K36TR_TRACEME, NULL, 0);
        close(p[0]);
        usleep(100000);
        if (write(p[1], "x", 1) != 1) _exit(1);
        usleep(100000);
        _exit(0);                             /* closing the last write end: EOF for the reader */
    }
    close(p[0]); close(p[1]);
    int a = reap(r), b = reap(w);
    stop();
    say(t, a == 0 && b == 0, "reader saw 1 byte then end of file");
    int ib = -1;
    for (int i = 0; i < nev; i++)
        if (ev[i].kind == K36TR_EV_PIPE_BLOCK && ev[i].pid == r && ev[i].u.pipe.side == K36TR_PIPE_READER) { ib = i; break; }
    say(t, ib >= 0 && ev[ib].u.pipe.count == 0 && ev[ib].u.pipe.writers >= 1, "PIPE_BLOCK by the reader: empty pipe, a writer left");
    int ie = ib < 0 ? -1 : find(ib, K36TR_EV_PIPE_EOF, w);
    say(t, ie > ib && ev[ie].u.pipe.pipe_id == ev[ib].u.pipe.pipe_id && ev[ie].u.pipe.writers == 0,
        "PIPE_EOF when the writer's last end closes");
    int iw = ie < 0 ? -1 : find(ie, K36TR_EV_PIPE_WAKE, r);
    say(t, iw > ie && ev[iw].u.pipe.result == 0, "the reader's PIPE_WAKE after it: 0 bytes = end of file");
    return 0;
}

static int t_epipe(void) {
    const char *t = "epipe";
    if (start(K36TR_MODE_PROC, K36TR_M_SYNC | K36TR_M_EXIT, 0) < 0) { say(t, 0, "START failed"); return 1; }
    int p[2];
    if (pipe(p) < 0) { say(t, 0, "pipe"); return 1; }
    pid_t w = fork();
    if (w == 0) {
        k36_trace_ctl(K36TR_TRACEME, NULL, 0);
        signal(SIGPIPE, SIG_IGN);
        close(p[0]);
        ssize_t n = write(p[1], "x", 1);
        _exit(n == -1 && errno == EPIPE ? 0 : 1);
    }
    close(p[0]); close(p[1]);
    int a = reap(w);
    stop();
    say(t, a == 0, "write failed with EPIPE");
    say(t, find(0, K36TR_EV_PIPE_EPIPE, w) >= 0, "PIPE_EPIPE recorded");
    return 0;
}

/* the counter threads take and release the lock 80000 times: store only the contention */
static int keep_contention(const struct k36_trace_event *e) {
    return e->kind == K36TR_EV_LOCK_WAIT || e->kind == K36TR_EV_LOCK_HANDOFF;
}

static int t_lab6(void) {
    const char *t = "lab6-lock";
    keep = keep_contention;
    if (start(K36TR_MODE_SYSTEM, K36TR_M_SYNC | K36TR_M_EXIT, 0) < 0) { say(t, 0, "START failed"); return 1; }
    pid_t k = fork();
    if (k == 0) { execl("/bin/lab6test", "lab6test", "counter", (char *)0); _exit(127); }
    int rc = reap(k);
    stop();
    printf("IOS %s INFO lab6test exit status %d, %d events, %lu not stored\n", t, rc, nev, lost);
    int iw = -1, ih = -1;
    for (int i = 0; i < nev && ih < 0; i++) {
        if (ev[i].kind != K36TR_EV_LOCK_WAIT || strcmp(ev[i].u.sync.name, "lab6_counter_lock")) continue;
        for (int j = i + 1; j < nev && j < i + 50; j++)
            if (ev[j].kind == K36TR_EV_LOCK_HANDOFF && ev[j].pid == ev[i].pid && ev[j].u.sync.obj == ev[i].u.sync.obj) {
                iw = i; ih = j; break;
            }
    }
    say(t, iw >= 0 && ih > iw, "LOCK_WAIT on lab6_counter_lock, then LOCK_HANDOFF to the same thread");
    if (ih > iw) say(t, ev[iw].u.sync.other_pid != 0 && ev[iw].u.sync.other_pid != ev[iw].pid && ev[ih].u.sync.wait_ns > 0,
                     "the wait names another holder and the handoff has a wait time");
    return 0;
}

int main(int argc, char **argv) {
    const char *which = argc > 1 ? argv[1] : "all";
    int all = !strcmp(which, "all");
    if (all || !strcmp(which, "writer")) t_writer();
    if (all || !strcmp(which, "reader")) t_reader();
    if (all || !strcmp(which, "epipe")) t_epipe();
    if (!strcmp(which, "lab6")) t_lab6();
    printf("IOS ios_pipe %s\n", failed ? "FAILED" : "DONE");
    return failed;
}
