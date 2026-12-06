/* th_tracesess: a tracing session belongs to the THREAD that started it, and ends when that
 * thread does (review finding 2: a session whose owner was a non-leader thread that
 * exited, or a leader freed by another thread's exec, stayed active for ever with a
 * pointer to a freed struct proc, and every later K36TR_START failed with EBUSY).
 *   1  a non-leader thread starts a session and exits; the process goes on
 *   2  ... and then the whole process exits
 *   3  the main thread starts a session, another thread calls exec
 *   4  a non-leader thread starts a session, the main thread exits (pthread_exit) first
 * After each, STATUS must say no session, and a new session must start. */
#include "thlib.h"
#include <k36_trace.h>

static long tctl(long op, long arg, long val) { return raw(SYS_k36_trace_ctl, op, arg, val, 0, 0, 0); }
static void *starter(void *a) {
    struct k36_trace_config c = { K36TR_MODE_PROC, 0, 0, 0 };
    *(long *)a = tctl(K36TR_START, (long)&c, 0);
    return 0;
}
static int active(void) {
    struct k36_trace_status st;
    memset(&st, 0, sizeof st);
    tctl(K36TR_STATUS, (long)&st, 0);
    return (int)st.active;
}
static int try_start(void) {
    struct k36_trace_config c = { K36TR_MODE_PROC, 0, 0, 0 };
    long r = tctl(K36TR_START, (long)&c, 0);
    if (r == 0) tctl(K36TR_STOP, 0, 0);
    return (int)r;
}
static char *self;
static void *execer(void *a) {
    (void)a;
    struct timespec ts = { 0, 50 * 1000000L };
    nanosleep(&ts, 0);
    char *av[] = { self, "x", 0 };
    execve(self, av, 0);
    _exit(9);
}
static void *sleeper(void *a) {
    (void)a;
    struct timespec ts = { 0, 200 * 1000000L };
    nanosleep(&ts, 0);
    return 0;
}

int main(int argc, char **argv) {
    self = argv[0];
    if (argc > 1 && !strcmp(argv[1], "x")) return 0;          /* the exec'd image */
    for (int which = 1; which <= 4; which++) {
        int sync[2];
        pipe(sync);
        fflush(stdout);
        pid_t c = fork();
        if (c == 0) {
            long r = -1;
            pthread_t t;
            if (which == 1 || which == 2) {
                pthread_create(&t, 0, starter, &r);
                pthread_join(t, 0);
                if (which == 1) {
                    char ok = active() ? 'A' : 'n';   /* owner gone, process alive */
                    write(sync[1], &ok, 1);
                    struct timespec ts = { 0, 300 * 1000000L };
                    nanosleep(&ts, 0);
                }
                _exit(r == 0 ? 0 : 5);
            }
            if (which == 3) {
                struct k36_trace_config cfg = { K36TR_MODE_PROC, 0, 0, 0 };
                if (tctl(K36TR_START, (long)&cfg, 0)) _exit(5);
                pthread_create(&t, 0, execer, 0);
                for (;;) pause();
            }
            pthread_create(&t, 0, starter, &r);
            pthread_create(&t, 0, sleeper, 0);
            pthread_exit(0);
        }
        close(sync[1]);
        if (which == 1) {
            char ok = 0;
            read(sync[0], &ok, 1);
            CHECK(ok == 'n', "case 1: the session ended with its owner thread although the process lives (%c)", ok);
        }
        close(sync[0]);
        int st;
        waitpid(c, &st, 0);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "case %d: child status %#x", which, st);
        CHECK(!active(), "case %d: no session is left active", which);
        int r = try_start();
        CHECK(r == 0, "case %d: a new session can start: %d", which, r);
    }
    return th_done("th_tracesess");
}
