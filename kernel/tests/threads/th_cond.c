/* th_cond: condition variables. signal wakes one waiter, broadcast wakes all of them,
 * timedwait times out (not early, about on time) and returns with the mutex held, a
 * signal with nobody waiting is not remembered, and the monotonic-clock attribute. */
#include "thlib.h"

static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t c = PTHREAD_COND_INITIALIZER;
static int ready, woke, gen;

static void *waiter(void *arg) {
    (void)arg;
    pthread_mutex_lock(&m);
    int my = gen;
    ready++;
    while (gen == my) pthread_cond_wait(&c, &m);
    woke++;
    pthread_mutex_unlock(&m);
    return 0;
}

static void wait_ready(int n) {
    for (;;) {
        pthread_mutex_lock(&m);
        int r = ready;
        pthread_mutex_unlock(&m);
        if (r >= n) break;
        struct timespec ts = { 0, 2 * 1000000L };
        nanosleep(&ts, 0);
    }
    struct timespec ts = { 0, 20 * 1000000L };   /* let them reach the futex sleep */
    nanosleep(&ts, 0);
}

static void abs_in(struct timespec *ts, int clock, long ms) {
    clock_gettime(clock, ts);
    ts->tv_nsec += (ms % 1000) * 1000000L;
    ts->tv_sec += ms / 1000 + ts->tv_nsec / 1000000000L;
    ts->tv_nsec %= 1000000000L;
}

int main(void) {
    pthread_t t[8];
    /* signal: one at a time */
    for (int i = 0; i < 3; i++) pthread_create(&t[i], 0, waiter, 0);
    wait_ready(3);
    pthread_mutex_lock(&m);
    gen++;                              /* the condition changes for all three ... */
    pthread_cond_signal(&c);            /* ... but only one is woken */
    pthread_mutex_unlock(&m);
    struct timespec ts = { 0, 100 * 1000000L };
    nanosleep(&ts, 0);
    pthread_mutex_lock(&m);
    int w1 = woke;
    pthread_mutex_unlock(&m);
    CHECK(w1 == 1, "signal woke %d threads (1 expected)", w1);
    pthread_cond_signal(&c);
    pthread_cond_signal(&c);
    for (int i = 0; i < 3; i++) pthread_join(t[i], 0);
    CHECK(woke == 3, "all three after two more signals: %d", woke);

    /* broadcast: all of them */
    ready = woke = 0;
    for (int i = 0; i < 8; i++) pthread_create(&t[i], 0, waiter, 0);
    wait_ready(8);
    pthread_mutex_lock(&m);
    gen++;
    pthread_cond_broadcast(&c);
    pthread_mutex_unlock(&m);
    for (int i = 0; i < 8; i++) pthread_join(t[i], 0);
    CHECK(woke == 8, "broadcast woke %d of 8", woke);

    /* a signal nobody waits for is lost (not a semaphore) */
    pthread_cond_signal(&c);
    struct timespec dl;
    pthread_mutex_lock(&m);
    abs_in(&dl, CLOCK_REALTIME, 50);
    int r = pthread_cond_timedwait(&c, &m, &dl);
    CHECK(r == ETIMEDOUT, "an earlier signal is not remembered: %d", r);
    pthread_mutex_unlock(&m);

    /* timedwait: 200 ms */
    pthread_mutex_lock(&m);
    long t0 = now_ms();
    abs_in(&dl, CLOCK_REALTIME, 200);
    r = pthread_cond_timedwait(&c, &m, &dl);
    long el = now_ms() - t0;
    CHECK(r == ETIMEDOUT, "timedwait result %d", r);
    CHECK(el >= 195 && el < 400, "timedwait took %ld ms (200 expected)", el);
    CHECK(pthread_mutex_trylock(&m) == EBUSY, "the mutex is held again after the time-out");
    pthread_mutex_unlock(&m);
    NOTE("timedwait of 200 ms returned ETIMEDOUT after %ld ms", el);

    /* monotonic clock */
    pthread_condattr_t ca;
    pthread_cond_t mc;
    pthread_condattr_init(&ca);
    CHECK(pthread_condattr_setclock(&ca, CLOCK_MONOTONIC) == 0, "setclock");
    pthread_cond_init(&mc, &ca);
    pthread_mutex_lock(&m);
    t0 = now_ms();
    abs_in(&dl, CLOCK_MONOTONIC, 100);
    r = pthread_cond_timedwait(&mc, &m, &dl);
    el = now_ms() - t0;
    pthread_mutex_unlock(&m);
    CHECK(r == ETIMEDOUT && el >= 95 && el < 300, "monotonic timedwait %d after %ld ms", r, el);
    /* a deadline in the past */
    pthread_mutex_lock(&m);
    abs_in(&dl, CLOCK_REALTIME, -10);
    CHECK(pthread_cond_timedwait(&c, &m, &dl) == ETIMEDOUT, "past deadline");
    pthread_mutex_unlock(&m);
    return th_done("th_cond");
}
