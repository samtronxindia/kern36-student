/* tr_pace TEST: kernel-level checks of the scheduling/process events (kinds 16-31) and of
 * pacing (k36_trace_ctl ops 7-12; user/include/k36_trace.h, docs/tracing.md section 12).
 * Prints "TRPACE <test> OK ..." or "TRPACE <test> FAIL ..." lines for run_tests.py.
 *   events    fork, a child that sleeps 20 ms and exits 3, wait: the exact event sequence
 *   block     what a blocked process waits for: a pipe (read, write), a child, a sleep
 *   signals   SIGUSR1 to a handler, an ignored SIGINT, SIGTERM's default action, an orphan
 *   step      step mode: each CONTINUE lets exactly one paced event through, then a hold
 *   slow      slow motion: 10 decisions at 100 ms each take at least ~1 s
 *   pause     PAUSE holds at once, CONTINUE releases; held time is reported
 *   mode      changing the mode releases a hold
 *   watchdog  the owner sleeps while the system is held: the watchdog releases it
 *   kill      the owner is killed (SIGKILL) while the system is held: nothing hangs
 *   exit      the owner exits while the system is held: nothing hangs
 *   setsched NAME   switch the policy (root); prints the policy in use afterwards
 *   perm      (as an ordinary user) pacing ops of somebody else's session, SETSCHED */
#include <errno.h>
#include <stdarg.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include "../../../user/include/k36_trace.h"

static long ctl(int op, void *arg, long val) { return syscall(SYS_k36_trace_ctl, op, arg, val); }
static long rd(struct k36_trace_event *b, long max, long timeout) {
    return syscall(SYS_k36_trace_read, b, max, timeout);
}

#define MAXEV 4096
static struct k36_trace_event ev[MAXEV];
static int nev, failed;
static const char *test;

static void fail(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void fail(const char *fmt, ...) {
    va_list ap;
    printf("TRPACE %s FAIL ", test);
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf(" (errno %d)\n", errno);
    failed = 1;
}

static long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000;
}

static void msleep(long ms) {
    struct timespec t = { ms / 1000, (ms % 1000) * 1000000L };
    while (nanosleep(&t, &t) < 0 && errno == EINTR) ;
}

static void burn(long ms) {
    long end = now_ms() + ms;
    while (now_ms() < end) ;
}

static int start(uint32_t mask) {
    struct k36_trace_config c = { K36TR_MODE_PROC, mask, K36TR_FOLLOW, 0 };
    if (ctl(K36TR_START, &c, 0) < 0) { fail("START"); return -1; }
    return 0;
}

static int pace(uint32_t mode, uint32_t delay, uint64_t kinds, uint32_t watchdog) {
    struct k36_trace_pace p = { mode, delay, kinds, watchdog, 0 };
    return (int)ctl(K36TR_PACE, &p, 0);
}

static struct k36_trace_pace_status pstatus(void) {
    struct k36_trace_pace_status s;
    memset(&s, 0, sizeof s);
    ctl(K36TR_PACE_STATUS, &s, 0);
    return s;
}

/* Read everything that is there, waiting up to ms for more after the last batch. */
static void collect(long ms) {
    long n;
    while (nev < MAXEV && (n = rd(ev + nev, MAXEV - nev, ms)) > 0) nev += (int)n;
}

/* fork a traced child running fn */
static int child(void (*fn)(void)) {
    int pid = fork();
    if (pid == 0) {
        if (ctl(K36TR_TRACEME, NULL, 0) < 0) _exit(100);
        fn();
        _exit(0);
    }
    return pid;
}

/* The index of the first event at or after `from` with this kind and pid (-1: none). */
static int find(int from, int kind, int pid) {
    for (int i = from; i < nev; i++)
        if (ev[i].kind == kind && (pid < 0 || ev[i].pid == pid)) return i;
    return -1;
}

/* ---- events ------------------------------------------------------------------------------ */

static void sleeper(void) { msleep(20); _exit(3); }

static void t_events(void) {
    if (start(K36TR_M_SCHED | K36TR_M_PROC) < 0) return;
    if (ctl(K36TR_TRACEME, NULL, 0) < 0 && errno != EPERM) fail("TRACEME self");
    int me = getpid();
    struct k36_trace_config c = { K36TR_MODE_PROC, K36TR_M_SCHED | K36TR_M_PROC, K36TR_FOLLOW, 0 };
    (void)c;
    int pid = fork();
    if (pid == 0) {                     /* the child: traced, forks the grandchild */
        ctl(K36TR_TRACEME, NULL, 0);
        int g = fork();
        if (g == 0) sleeper();
        int st;
        waitpid(g, &st, 0);
        _exit(WIFEXITED(st) ? WEXITSTATUS(st) : 99);
    }
    int st;
    waitpid(pid, &st, 0);
    collect(100);
    ctl(K36TR_STOP, NULL, 0);
    collect(0);
    (void)me;
    /* the grandchild's pid: the FORK event of the child */
    int f = find(0, K36TR_EV_PROC_FORK, pid);
    if (f < 0) { fail("no PROC_FORK by %d (%d events)", pid, nev); return; }
    int g = ev[f].u.fork.child_pid;
    int i;
    if ((i = find(f, K36TR_EV_SCHED_READY, g)) < 0 || ev[i].u.ready.why != K36TR_READY_NEW)
        { fail("no READY(NEW) for %d", g); return; }
    int blk = find(f, K36TR_EV_SCHED_STOP, pid);
    if (blk < 0 || ev[blk].u.stop.why != K36TR_STOP_BLOCK || ev[blk].u.stop.waited != K36TR_WAIT_CHILD ||
        ev[blk].u.stop.wait_arg != g || ev[blk].u.stop.syscall_nr != 61)
        { fail("parent's STOP: want BLOCK on CHILD %d in wait4", g); return; }
    int run = find(f, K36TR_EV_SCHED_RUN, g);
    if (run < 0 || !(ev[run].u.run.flags & K36TR_RUNF_FIRST)) { fail("no first RUN of %d", g); return; }
    int sl = find(run, K36TR_EV_SCHED_STOP, g);
    if (sl < 0 || ev[sl].u.stop.why != K36TR_STOP_BLOCK || ev[sl].u.stop.waited != K36TR_WAIT_SLEEP ||
        ev[sl].u.stop.wait_arg < 15 || ev[sl].u.stop.wait_arg > 21)
        { fail("grandchild's STOP: want BLOCK SLEEP ~20 ms, got why %d waited %d arg %lld",
               sl < 0 ? -1 : ev[sl].u.stop.why, sl < 0 ? -1 : ev[sl].u.stop.waited,
               sl < 0 ? -1LL : (long long)ev[sl].u.stop.wait_arg); return; }
    int wk = find(sl, K36TR_EV_SCHED_READY, g);
    if (wk < 0 || ev[wk].u.ready.why != K36TR_READY_TIMEOUT || ev[wk].u.ready.waited != K36TR_WAIT_SLEEP ||
        ev[wk].u.ready.slept_ns < 15000000ULL)
        { fail("grandchild's wake-up: want READY TIMEOUT after >= 15 ms"); return; }
    int ex = find(wk, K36TR_EV_PROC_EXIT, g);
    if (ex < 0 || ev[ex].u.pexit.status != (3 << 8) || ev[ex].u.pexit.ppid != pid)
        { fail("PROC_EXIT of %d: want status 0x300, parent %d", g, pid); return; }
    int se = find(ex, K36TR_EV_SCHED_STOP, g);
    if (se < 0 || ev[se].u.stop.why != K36TR_STOP_EXIT) { fail("no STOP(EXIT) of %d", g); return; }
    int pw = find(ex, K36TR_EV_SCHED_READY, pid);
    if (pw < 0 || ev[pw].u.ready.why != K36TR_READY_WOKEN || ev[pw].u.ready.waited != K36TR_WAIT_CHILD ||
        ev[pw].u.ready.waker_pid != g)
        { fail("parent's wake-up: want WOKEN from CHILD by %d", g); return; }
    int rp = find(pw, K36TR_EV_PROC_REAP, pid);
    if (rp < 0 || rp < se || ev[rp].u.reap.child_pid != g || ev[rp].u.reap.status != (3 << 8))
        { fail("no PROC_REAP of %d by %d", g, pid); return; }
    if (find(0, K36TR_EV_SCHED_RUN, -1) < 0 || strncmp(ev[run].u.run.policy, "", 1) == 0)
        { fail("RUN without a policy name"); return; }
    /* order: FORK < READY(new) ... STOP(block) ... EXIT < REAP, already checked by find() */
    printf("TRPACE events OK %d events; fork %d->%d, sleep %lld ms, zombie for %llu us, policy %.8s\n",
           nev, pid, g, (long long)ev[sl].u.stop.wait_arg, (unsigned long long)ev[rp].u.reap.zombie_ns / 1000,
           ev[run].u.run.policy);
}

/* ---- block: what a process waits for -------------------------------------------------- */

static int pfd[2];
static void pipe_reader(void) { char c; close(pfd[1]); read(pfd[0], &c, 1); }
static void pipe_writer(void) {
    static char buf[4096];
    close(pfd[0]);
    for (int i = 0; i < 64; i++) write(pfd[1], buf, sizeof buf);   /* 256 KiB: the pipe fills */
}

static int block_of(int pid, int waited) {
    for (int i = 0; i < nev; i++)
        if (ev[i].kind == K36TR_EV_SCHED_STOP && ev[i].pid == pid && ev[i].u.stop.why == K36TR_STOP_BLOCK &&
            ev[i].u.stop.waited == waited)
            return i;
    return -1;
}

static void t_block(void) {
    if (start(K36TR_M_SCHED) < 0) return;
    pipe(pfd);
    int r = child(pipe_reader);
    msleep(50);
    write(pfd[1], "x", 1);
    waitpid(r, NULL, 0);
    close(pfd[0]); close(pfd[1]);
    pipe(pfd);
    int w = child(pipe_writer);
    msleep(50);
    static char sink[4096];
    close(pfd[1]);
    while (read(pfd[0], sink, sizeof sink) > 0) ;
    waitpid(w, NULL, 0);
    close(pfd[0]);
    collect(100);
    ctl(K36TR_STOP, NULL, 0);
    collect(0);
    int a = block_of(r, K36TR_WAIT_PIPE_READ), b = block_of(w, K36TR_WAIT_PIPE_WRITE);
    if (a < 0) { fail("reader %d: no BLOCK on PIPE_READ", r); return; }
    if (ev[a].u.stop.syscall_nr != 0 || strncmp(ev[a].u.stop.object, "pipe-r", 6))
        { fail("reader: want read() on pipe-r, got nr %d object %.12s", ev[a].u.stop.syscall_nr,
               ev[a].u.stop.object); return; }
    if (b < 0) { fail("writer %d: no BLOCK on PIPE_WRITE", w); return; }
    int wk = find(a, K36TR_EV_SCHED_READY, r);
    if (wk < 0 || ev[wk].u.ready.waited != K36TR_WAIT_PIPE_READ || ev[wk].u.ready.waker_pid != getpid())
        { fail("reader's wake-up: want WOKEN from PIPE_READ by %d", getpid()); return; }
    printf("TRPACE block OK pipe read fd %lld (%.12s), pipe write fd %lld (%.12s)\n",
           (long long)ev[a].u.stop.wait_arg, ev[a].u.stop.object, (long long)ev[b].u.stop.wait_arg,
           ev[b].u.stop.object);
}

/* ---- signals and orphans ------------------------------------------------------------- */

static volatile sig_atomic_t got;
static void on_usr1(int s) { (void)s; got = 1; }
static void sig_target(void) {
    signal(SIGUSR1, on_usr1);
    signal(SIGINT, SIG_IGN);
    while (!got) msleep(5);
    for (;;) msleep(1000);
}
static void orphan_maker(void) {
    if (fork() == 0) { msleep(100); _exit(0); }
    _exit(0);
}

static void t_signals(void) {
    if (start(K36TR_M_PROC) < 0) return;
    int t = child(sig_target);
    msleep(30);
    kill(t, SIGUSR1);
    msleep(30);
    kill(t, SIGINT);
    kill(t, SIGTERM);
    int st;
    waitpid(t, &st, 0);
    int o = child(orphan_maker);
    waitpid(o, NULL, 0);
    msleep(200);
    collect(100);
    ctl(K36TR_STOP, NULL, 0);
    collect(0);
    int me = getpid(), ok_usr1 = 0, ok_h = 0, ok_int = 0, ok_term = 0, ok_kill = 0, ok_orph = 0;
    for (int i = 0; i < nev; i++) {
        const struct k36_trace_event *e = &ev[i];
        if (e->kind == K36TR_EV_PROC_SIGNAL && e->pid == t) {
            if (e->u.sig.sig == SIGUSR1 && e->u.sig.sender_pid == me && e->u.sig.result == K36TR_SIGR_PENDING) ok_usr1 = 1;
            if (e->u.sig.sig == SIGINT && e->u.sig.result == K36TR_SIGR_IGNORED) ok_int = 1;
            if (e->u.sig.sig == SIGTERM && e->u.sig.result == K36TR_SIGR_PENDING) ok_term = 1;
        }
        if (e->kind == K36TR_EV_PROC_SIGACT && e->pid == t) {
            if (e->u.sigact.sig == SIGUSR1 && e->u.sigact.action == K36TR_SIGA_HANDLER && e->u.sigact.handler) ok_h = 1;
            if (e->u.sigact.sig == SIGTERM && e->u.sigact.action == K36TR_SIGA_KILL) ok_kill = 1;
        }
        if (e->kind == K36TR_EV_PROC_ORPHAN && e->u.orphan.old_ppid == o && e->u.orphan.new_ppid == 1) ok_orph = 1;
    }
    if (!(ok_usr1 && ok_h && ok_int && ok_term && ok_kill && ok_orph))
        fail("usr1 %d handler %d int-ignored %d term %d kill %d orphan %d", ok_usr1, ok_h, ok_int, ok_term,
             ok_kill, ok_orph);
    else if (!WIFSIGNALED(st) || WTERMSIG(st) != SIGTERM)
        fail("target status %#x", st);
    else
        printf("TRPACE signals OK handler, ignore, default kill, orphan adopted by init\n");
}

/* ---- pacing ------------------------------------------------------------------------------ */

static void yielder(void) { for (int i = 0; i < 20; i++) { sched_yield(); burn(1); } }

/* Count events of kind k after index from */
static int count_kind(int from, int kind) {
    int n = 0;
    for (int i = from; i < nev; i++) if (ev[i].kind == kind) n++;
    return n;
}

static void t_step(void) {
    if (start(K36TR_M_SCHED) < 0) return;
    uint64_t kinds = 1ULL << K36TR_EV_SCHED_RUN;
    if (pace(K36TR_PACE_STEP, 0, kinds, 5000) < 0) { fail("PACE STEP"); return; }
    int c = child(yielder);
    int steps = 0, bad = 0;
    for (int k = 0; k < 8; k++) {
        /* wait for the hold */
        long until = now_ms() + 3000;
        struct k36_trace_pace_status s;
        int before = nev;
        do { collect(20); s = pstatus(); } while (!s.held && now_ms() < until);
        if (!s.held) { fail("step %d: the system was not held", k); break; }
        msleep(100);                        /* held: nothing traced may run meanwhile */
        collect(0);
        int runs = count_kind(before, K36TR_EV_SCHED_RUN);
        int holds = count_kind(before, K36TR_EV_PACE_HOLD);
        if (runs != 1 || holds != 1) bad++;
        steps++;
        if (ctl(K36TR_CONTINUE, NULL, 1) < 0) { fail("CONTINUE"); break; }
    }
    pace(K36TR_PACE_OFF, 0, 0, 0);
    waitpid(c, NULL, 0);
    collect(50);
    ctl(K36TR_STOP, NULL, 0);
    if (failed) return;
    if (bad) fail("%d of %d steps did not show exactly one paced event and one hold", bad, steps);
    else printf("TRPACE step OK %d steps, one RUN event and one hold each\n", steps);
}

static void t_slow(void) {
    if (start(K36TR_M_SCHED) < 0) return;
    if (pace(K36TR_PACE_SLOW, 100, 1ULL << K36TR_EV_SCHED_RUN, 0) < 0) { fail("PACE SLOW"); return; }
    long t0 = now_ms();
    int c = child(yielder);
    waitpid(c, NULL, 0);
    long t = now_ms() - t0;
    collect(50);
    pace(K36TR_PACE_OFF, 0, 0, 0);
    collect(0);
    ctl(K36TR_STOP, NULL, 0);
    int runs = count_kind(0, K36TR_EV_SCHED_RUN);
    struct k36_trace_pace_status s = pstatus();
    if (runs < 10) fail("only %d RUN events", runs);
    else if (t < (runs - 2) * 100L * 8 / 10) fail("%d RUN events in %ld ms: not slowed down", runs, t);
    else if (s.held_total_ns < 500000000ULL) fail("held only %llu ms", (unsigned long long)(s.held_total_ns / 1000000));
    else printf("TRPACE slow OK %d decisions in %ld ms (held %llu ms)\n", runs, t,
                (unsigned long long)(s.held_total_ns / 1000000));
}

static void spinner(void) { burn(400); }

static void t_pause(void) {
    if (start(K36TR_M_SCHED) < 0) return;
    if (pace(K36TR_PACE_RUN, 0, 0, 0) < 0) { fail("PACE RUN"); return; }
    int c = child(spinner);
    msleep(50);
    if (ctl(K36TR_PAUSE, NULL, 0) < 0) { fail("PAUSE"); return; }
    struct k36_trace_pace_status s = pstatus();
    if (!s.held) { fail("PAUSE did not hold"); return; }
    msleep(300);
    s = pstatus();
    collect(0);
    int during = count_kind(0, K36TR_EV_SCHED_RUN);   /* nothing is picked while held */
    if (!s.held || (s.parked_pid != c && s.parked_pid != 0))
        fail("held %u parked %d, want the spinner %d or nobody", s.held, s.parked_pid, c);
    ctl(K36TR_CONTINUE, NULL, 1);
    s = pstatus();
    if (s.held) fail("CONTINUE did not release");
    long t0 = now_ms();
    waitpid(c, NULL, 0);
    collect(50);
    ctl(K36TR_STOP, NULL, 0);
    int r = find(0, K36TR_EV_PACE_RELEASE, -1);
    int h = find(0, K36TR_EV_PACE_HOLD, -1);
    if (r < 0 || ev[r].u.release.why != K36TR_REL_CONTINUE || ev[r].u.release.held_ns < 250000000ULL)
        fail("no RELEASE(CONTINUE) after >= 250 ms");
    for (int i = h + 1; h >= 0 && i < r; i++)
        if (ev[i].kind == K36TR_EV_SCHED_RUN) { fail("a RUN event while held"); break; }
    (void)during;
    if (!failed) printf("TRPACE pause OK held %llu ms, no decision meanwhile; the spinner %d finished %ld ms after\n",
                        (unsigned long long)(ev[r].u.release.held_ns / 1000000), c, now_ms() - t0);
}

static void t_mode(void) {
    if (start(K36TR_M_SCHED) < 0) return;
    pace(K36TR_PACE_STEP, 0, 1ULL << K36TR_EV_SCHED_RUN, 0);
    int c = child(yielder);
    long until = now_ms() + 3000;
    while (!pstatus().held && now_ms() < until) msleep(10);
    if (!pstatus().held) { fail("no hold"); return; }
    pace(K36TR_PACE_RUN, 0, 0, 0);              /* a mode change releases */
    if (pstatus().held) fail("still held after the mode change");
    waitpid(c, NULL, 0);
    collect(50);
    ctl(K36TR_STOP, NULL, 0);
    int r = find(0, K36TR_EV_PACE_RELEASE, -1);
    if (r < 0 || ev[r].u.release.why != K36TR_REL_MODE) fail("no RELEASE(MODE)");
    if (!failed) printf("TRPACE mode OK\n");
}

static void t_watchdog(void) {
    if (start(K36TR_M_SCHED) < 0) return;
    pace(K36TR_PACE_STEP, 0, 1ULL << K36TR_EV_SCHED_RUN, 500);     /* watchdog 0.5 s */
    long t0 = now_ms();
    int c = child(yielder);
    msleep(3000);                    /* the owner says nothing: the watchdog must release */
    collect(0);
    struct k36_trace_pace_status s = pstatus();
    pace(K36TR_PACE_OFF, 0, 0, 0);
    waitpid(c, NULL, 0);
    collect(50);
    ctl(K36TR_STOP, NULL, 0);
    int r = find(0, K36TR_EV_PACE_RELEASE, -1);
    if (!s.watchdog_releases || r < 0 || ev[r].u.release.why != K36TR_REL_WATCHDOG)
        fail("no watchdog release (watchdog_releases %u)", s.watchdog_releases);
    else
        printf("TRPACE watchdog OK %u watchdog releases in %ld ms\n", s.watchdog_releases, now_ms() - t0);
}

/* kill / exit: the owner dies while the system is held. The parent of the owner (this
 * program's first process, NOT traced, NOT the owner) checks that the traced child still
 * finishes. */
static void t_die(int how) {
    int owner = fork();
    if (owner == 0) {
        if (start(K36TR_M_SCHED) < 0) _exit(1);
        pace(K36TR_PACE_STEP, 0, 1ULL << K36TR_EV_SCHED_RUN, 600000);    /* no watchdog help */
        int c = fork();
        if (c == 0) {
            ctl(K36TR_TRACEME, NULL, 0);
            yielder();
            printf("TRPACE %s child finished\n", test);
            fflush(stdout);
            _exit(0);
        }
        long until = now_ms() + 3000;
        while (!pstatus().held && now_ms() < until) msleep(10);
        printf("TRPACE %s owner: held=%u, now %s\n", test, pstatus().held, how ? "exiting" : "killing myself");
        fflush(stdout);
        if (how) _exit(0);
        kill(getpid(), SIGKILL);
        for (;;) pause();
    }
    int st;
    waitpid(owner, &st, 0);
    long t0 = now_ms();
    struct k36_trace_status ts;
    memset(&ts, 0, sizeof ts);
    ctl(K36TR_STATUS, &ts, 0);
    struct k36_trace_pace_status s = pstatus();
    msleep(500);                      /* the orphaned child runs to its end meanwhile */
    if (ts.active || s.held || s.mode != K36TR_PACE_OFF) fail("session active %u held %u mode %u", ts.active, s.held, s.mode);
    else printf("TRPACE %s OK the owner %s; no session, no hold (%ld ms)\n", test,
                how ? "exited" : "was killed", now_ms() - t0);
}

static void t_perm(void) {
    /* run as an ordinary user: SETSCHED is root's; pacing without a session */
    if (ctl(K36TR_SETSCHED, "rr", 0) == 0 || errno != EPERM) fail("SETSCHED as a user: want EPERM");
    if (ctl(K36TR_CONTINUE, NULL, 1) == 0 || errno != ENOENT) fail("CONTINUE without a session: want ENOENT");
    struct k36_trace_pace p = { K36TR_PACE_STEP, 0, 0, 0, 0 };
    if (ctl(K36TR_PACE, &p, 0) == 0 || errno != ENOENT) fail("PACE without a session: want ENOENT");
    if (start(K36TR_M_SCHED) < 0) return;
    if (ctl(K36TR_PAUSE, NULL, 0) == 0 || errno != EINVAL) fail("PAUSE with pacing off: want EINVAL");
    p.mode = K36TR_PACE_SLOW; p.delay_ms = 0;
    if (ctl(K36TR_PACE, &p, 0) == 0 || errno != EINVAL) fail("SLOW with 0 ms: want EINVAL");
    p.mode = 9;
    if (ctl(K36TR_PACE, &p, 0) == 0 || errno != EINVAL) fail("mode 9: want EINVAL");
    int pid = fork();
    if (pid == 0) {                  /* not the owner */
        struct k36_trace_pace q = { K36TR_PACE_STEP, 0, 0, 0, 0 };
        _exit(ctl(K36TR_PACE, &q, 0) == 0 || errno != EPERM ? 1 : ctl(K36TR_CONTINUE, NULL, 1) == 0 ? 2 : 0);
    }
    int st;
    waitpid(pid, &st, 0);
    if (!WIFEXITED(st) || WEXITSTATUS(st)) fail("a non-owner could pace (%d)", WEXITSTATUS(st));
    ctl(K36TR_STOP, NULL, 0);
    if (!failed) printf("TRPACE perm OK\n");
}

static void t_setsched(const char *name) {
    long r = ctl(K36TR_SETSCHED, (void *)name, 0);
    struct k36_trace_pace_status s = pstatus();
    printf("TRPACE setsched %s: %s, policy now %.8s\n", name, r < 0 ? strerror(errno) : "ok", s.policy);
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: tr_pace TEST\n"); return 2; }
    test = argv[1];
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (!strcmp(test, "events")) t_events();
    else if (!strcmp(test, "block")) t_block();
    else if (!strcmp(test, "signals")) t_signals();
    else if (!strcmp(test, "step")) t_step();
    else if (!strcmp(test, "slow")) t_slow();
    else if (!strcmp(test, "pause")) t_pause();
    else if (!strcmp(test, "mode")) t_mode();
    else if (!strcmp(test, "watchdog")) t_watchdog();
    else if (!strcmp(test, "kill")) t_die(0);
    else if (!strcmp(test, "exit")) t_die(1);
    else if (!strcmp(test, "perm")) t_perm();
    else if (!strcmp(test, "setsched") && argc > 2) t_setsched(argv[2]);
    else { fprintf(stderr, "tr_pace: unknown test %s\n", test); return 2; }
    return failed;
}
