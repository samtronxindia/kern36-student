/* tr_ctl TEST: checks of the tracing system calls themselves (k36_trace_ctl 1300,
 * k36_trace_read 1301; user/include/k36_trace.h). Prints "TRCTL <test> OK ..." or
 * "TRCTL <test> FAIL ..." lines for run_trace_tests.py. Tests:
 *   overflow  a traced child makes far more system calls than the buffer holds while
 *             nobody reads: the kernel must drop and count, never block or hang
 *   off       no session, or a session with nobody traced: no events at all
 *   mask      a session that records only process exits
 *   perm      (run as an ordinary user) what such a user may not trace
 *   busy      a second session while one is running */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include "../../../user/include/k36_trace.h"

static long ctl(int op, void *arg, long val) {
    long r = syscall(SYS_k36_trace_ctl, op, arg, val);
    return r;          /* musl: -1 and errno */
}
static long rd(struct k36_trace_event *b, long max, long timeout) {
    return syscall(SYS_k36_trace_read, b, max, timeout);
}

static struct k36_trace_event ev[K36TR_BUFFER_EVENTS + 16];
static int failed;

static void fail(const char *t, const char *what) {
    printf("TRCTL %s FAIL %s (errno %d %s)\n", t, what, errno, strerror(errno));
    failed = 1;
}

static long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000;
}

static struct k36_trace_status status(void) {
    struct k36_trace_status st;
    memset(&st, 0, sizeof st);
    ctl(K36TR_STATUS, &st, 0);
    return st;
}

/* fork a child that (optionally) asks to be traced, then makes n getpid calls */
static int spawn(int traceme, int n, int code) {
    int pid = fork();
    if (pid == 0) {
        if (traceme && ctl(K36TR_TRACEME, NULL, 0) < 0) _exit(100);
        for (int i = 0; i < n; i++) syscall(SYS_getpid);
        _exit(code);
    }
    return pid;
}

static int t_overflow(void) {
    struct k36_trace_config cfg = { K36TR_MODE_PROC, K36TR_M_SYSCALL | K36TR_M_EXIT, 0, 0 };
    if (ctl(K36TR_START, &cfg, 0) < 0) { fail("overflow", "START"); return 1; }
    long t0 = now_ms();
    int pid = spawn(1, 3 * K36TR_BUFFER_EVENTS, 0);
    int st;
    waitpid(pid, &st, 0);
    long dt = now_ms() - t0;
    struct k36_trace_status s = status();
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) fail("overflow", "child failed");
    if (s.pending != K36TR_BUFFER_EVENTS) fail("overflow", "buffer not full");
    if (s.dropped == 0) fail("overflow", "no drops counted");
    if (s.recorded != K36TR_BUFFER_EVENTS) fail("overflow", "recorded != capacity");
    long n = rd(ev, K36TR_BUFFER_EVENTS + 16, 0);
    if (n != K36TR_BUFFER_EVENTS) fail("overflow", "read did not return the whole buffer");
    for (long i = 0; i < n; i++)
        if (ev[i].seq != (uint32_t)i) { fail("overflow", "sequence numbers"); break; }
    /* the TRACEME call itself is not recorded: the first event is the first getpid */
    if (n > 0 && (ev[0].kind != K36TR_EV_SYSCALL_ENTER || ev[0].pid != pid ||
                  ev[0].u.sys.nr != SYS_getpid))
        fail("overflow", "the first event is not the child's first getpid");
    long t1 = now_ms();
    long again = rd(ev, 16, 200);       /* empty, session active: must time out, not hang */
    long waited = now_ms() - t1;
    if (again != 0) fail("overflow", "second read not empty");
    if (waited < 150 || waited > 5000) fail("overflow", "timeout not honoured");
    ctl(K36TR_STOP, NULL, 0);
    s = status();
    if (s.active) fail("overflow", "still active after STOP");
    if (!failed)
        printf("TRCTL overflow OK recorded=%llu dropped=%llu child_ms=%ld read_timeout_ms=%ld\n",
               (unsigned long long)s.recorded, (unsigned long long)s.dropped, dt, waited);
    return failed;
}

static int t_off(void) {
    /* 1. no session: TRACEME fails, and nothing can be read */
    errno = 0;
    if (ctl(K36TR_TRACEME, NULL, 0) != -1 || errno != ENOENT) fail("off", "TRACEME without a session");
    /* 2. a session that traces nobody: untraced processes leave no events */
    struct k36_trace_config cfg = { K36TR_MODE_PROC, K36TR_M_ALL, K36TR_FOLLOW, 0 };
    if (ctl(K36TR_START, &cfg, 0) < 0) { fail("off", "START"); return 1; }
    int st, pid = spawn(0, 1000, 0);
    waitpid(pid, &st, 0);
    for (int i = 0; i < 100; i++) syscall(SYS_getpid);   /* the owner itself: never recorded */
    long n = rd(ev, 64, 100);
    if (n != 0) fail("off", "events from untraced processes");
    ctl(K36TR_STOP, NULL, 0);
    /* 3. after STOP, a process that was traced stops being traced at once */
    if (ctl(K36TR_START, &cfg, 0) < 0) { fail("off", "START 2"); return 1; }
    int p[2];
    if (pipe(p) < 0) { fail("off", "pipe"); return 1; }
    pid = fork();
    if (pid == 0) {
        char c;
        ctl(K36TR_TRACEME, NULL, 0);
        read(p[0], &c, 1);                       /* wait until tracing is off */
        for (int i = 0; i < 500; i++) syscall(SYS_getpid);
        _exit(0);
    }
    ctl(K36TR_STOP, NULL, 0);
    long before = rd(ev, 64, 0);                 /* whatever the child did before STOP */
    write(p[1], "x", 1);
    waitpid(pid, &st, 0);
    n = rd(ev, 64, 0);
    if (n != 0) fail("off", "events after STOP");
    if (!failed) printf("TRCTL off OK (events before STOP: %ld)\n", before);
    return failed;
}

static int t_mask(void) {
    struct k36_trace_config cfg = { K36TR_MODE_PROC, K36TR_M_EXIT, 0, 0 };
    if (ctl(K36TR_START, &cfg, 0) < 0) { fail("mask", "START"); return 1; }
    int st, pid = spawn(1, 50, 5);
    waitpid(pid, &st, 0);
    long n = rd(ev, 64, 100);
    ctl(K36TR_STOP, NULL, 0);
    if (n != 1 || ev[0].kind != K36TR_EV_EXIT || ev[0].pid != pid || ev[0].u.exit.status != (5 << 8))
        fail("mask", "expected exactly one EXIT event with status 5");
    if (!failed) printf("TRCTL mask OK\n");
    return failed;
}

static int t_perm(void) {
    if (geteuid() == 0) { printf("TRCTL perm FAIL run me as an ordinary user\n"); return 1; }
    struct k36_trace_config sys = { K36TR_MODE_SYSTEM, K36TR_M_ALL, 0, 0 };
    errno = 0;
    if (ctl(K36TR_START, &sys, 0) != -1 || errno != EPERM) fail("perm", "system-wide allowed");
    struct k36_trace_config one = { K36TR_MODE_PROC, K36TR_M_ALL, 0, 1 };
    errno = 0;
    if (ctl(K36TR_START, &one, 0) != -1 || errno != EPERM) fail("perm", "tracing pid 1 allowed");
    struct k36_trace_config none = { K36TR_MODE_PROC, K36TR_M_ALL, 0, 0 };
    if (ctl(K36TR_START, &none, 0) < 0) { fail("perm", "START of an own session"); return 1; }
    errno = 0;
    if (ctl(K36TR_ATTACH, NULL, 1) != -1 || errno != EPERM) fail("perm", "ATTACH to pid 1 allowed");
    int st, pid = spawn(1, 10, 0);               /* our own child: allowed */
    waitpid(pid, &st, 0);
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) fail("perm", "own child could not TRACEME");
    long n = rd(ev, 64, 100);
    if (n < 10) fail("perm", "own child's events missing");
    ctl(K36TR_STOP, NULL, 0);
    if (!failed) printf("TRCTL perm OK (own child: %ld events)\n", n);
    return failed;
}

static int t_busy(void) {
    struct k36_trace_config cfg = { K36TR_MODE_PROC, K36TR_M_ALL, 0, 0 };
    if (ctl(K36TR_START, &cfg, 0) < 0) { fail("busy", "START"); return 1; }
    int pid = fork();
    if (pid == 0) {
        errno = 0;
        long r = ctl(K36TR_START, &cfg, 0);
        int e = errno;
        errno = 0;
        long r2 = rd(ev, 4, 0);
        _exit(r == -1 && e == EBUSY && r2 == -1 && errno == EPERM ? 0 : 1);
    }
    int st;
    waitpid(pid, &st, 0);
    ctl(K36TR_STOP, NULL, 0);
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) fail("busy", "second session not refused (EBUSY), or a non-owner could read");
    if (!failed) printf("TRCTL busy OK\n");
    return failed;
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: tr_ctl overflow|off|mask|perm|busy\n"); return 2; }
    const char *t = argv[1];
    if (!strcmp(t, "overflow")) return t_overflow();
    if (!strcmp(t, "off")) return t_off();
    if (!strcmp(t, "mask")) return t_mask();
    if (!strcmp(t, "perm")) return t_perm();
    if (!strcmp(t, "busy")) return t_busy();
    fprintf(stderr, "tr_ctl: unknown test %s\n", t);
    return 2;
}
