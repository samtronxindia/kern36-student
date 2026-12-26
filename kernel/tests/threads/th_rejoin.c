/* th_rejoin: pthread_join and pthread_detach on a thread that is gone return ESRCH; they
 * used to read its unmapped control block (SIGSEGV). Each case is a child process, so that
 * a crash is one failed check. Then many threads joined, detached and ending on their own
 * at the same time: every one is freed exactly once. */
#include "thlib.h"
#include <sys/sysinfo.h>

static void nap(long ms) { struct timespec t = { 0, ms * 1000000L }; nanosleep(&t, 0); }
static void *quick(void *a) { return a; }
static void *napper(void *a) { nap(100); return a; }
static pthread_t target;
static void *joiner(void *a) { (void)a; return (void *)(long)pthread_join(target, 0); }

static int join_join(void) {
    pthread_t t;
    void *r = 0;
    if (pthread_create(&t, 0, quick, &t) || pthread_join(t, &r) || r != &t) return 1;
    return pthread_join(t, 0) == ESRCH ? 0 : 2;
}
static int join_detach(void) {
    pthread_t t;
    if (pthread_create(&t, 0, quick, 0) || pthread_join(t, 0)) return 1;
    return pthread_detach(t) == ESRCH ? 0 : 2;
}
static int detach_twice(void) {
    pthread_t t;
    if (pthread_create(&t, 0, napper, 0) || pthread_detach(t)) return 1;
    if (pthread_detach(t) != EINVAL || pthread_join(t, 0) != EINVAL) return 2;   /* it still runs */
    nap(300);
    return pthread_detach(t) == ESRCH && pthread_join(t, 0) == ESRCH ? 0 : 3;    /* it has ended */
}
static int detach_ended(void) {
    pthread_t t;
    if (pthread_create(&t, 0, quick, 0)) return 1;
    nap(100);
    return pthread_detach(t) == 0 && pthread_detach(t) == ESRCH ? 0 : 2;
}
static int two_joiners(void) {
    pthread_t a, b;
    void *ra, *rb;
    if (pthread_create(&target, 0, napper, 0)) return 1;
    pthread_create(&a, 0, joiner, 0);
    pthread_create(&b, 0, joiner, 0);
    pthread_join(a, &ra);
    pthread_join(b, &rb);
    return (long)ra + (long)rb == ESRCH ? 0 : 2;                                 /* one 0, one ESRCH */
}
static int in_fork_child(void) {                                                 /* threads after fork */
    pthread_t t;
    if (pthread_create(&t, 0, quick, 0) || pthread_join(t, 0)) return 1;
    pid_t p = fork();
    if (p == 0) {
        if (pthread_join(t, 0) != ESRCH) _exit(2);
        if (pthread_create(&t, 0, quick, 0) || pthread_join(t, 0)) _exit(3);
        _exit(pthread_join(t, 0) == ESRCH ? 0 : 4);
    }
    int st = -1;
    waitpid(p, &st, 0);
    return st;
}

static void *churn(void *a) {
    long bad = 0;
    for (int i = 0; i < 200; i++) {
        pthread_t t;
        if (pthread_create(&t, 0, quick, a)) { bad++; continue; }
        if (i % 3 == 0) sched_yield();
        if (i % 2) bad += pthread_detach(t) != 0;
        else bad += pthread_join(t, 0) != 0;
    }
    return (void *)bad;
}
static long churn_all(void) {
    pthread_t t[8];
    long bad = 0;
    void *r;
    for (int i = 0; i < 8; i++) pthread_create(&t[i], 0, churn, 0);
    for (int i = 0; i < 8; i++) { pthread_join(t[i], &r); bad += (long)r; }
    nap(200);                                            /* detached ones end */
    return bad;
}

int main(void) {
    static const struct { const char *name; int (*fn)(void); } cases[] = {
        { "join after join", join_join }, { "detach after join", join_detach },
        { "detach and join of a detached thread", detach_twice },
        { "detach of an ended thread, twice", detach_ended }, { "two joiners", two_joiners },
        { "in a fork child", in_fork_child },
    };
    CHECK(pthread_join(pthread_self(), 0) == EDEADLK, "join self");
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        fflush(stdout);
        pid_t p = fork();
        if (p == 0) _exit(cases[i].fn());
        int st = -1;
        waitpid(p, &st, 0);
        CHECK(st == 0, "%s: status %#x", cases[i].name, st);
    }
    struct sysinfo a, b;
    CHECK(churn_all() == 0, "churn");                    /* page tables and pools exist now */
    sysinfo(&a);
    CHECK(churn_all() == 0, "churn");
    sysinfo(&b);
    CHECK(a.freeram == b.freeram, "leak: free memory %lu -> %lu", a.freeram, b.freeram);
    return th_done("th_rejoin");
}
