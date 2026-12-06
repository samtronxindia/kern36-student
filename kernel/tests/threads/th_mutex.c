/* th_mutex: mutual exclusion under contention (4 threads that yield INSIDE the critical
 * section, so the others really find it locked and sleep in the kernel), trylock, the
 * recursive and errorcheck types, timedlock with a time-out, and the invariant that at
 * most one thread is inside at any time. */
#include "thlib.h"

static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
static volatile int inside, max_inside;
static volatile long total;
#define NT 4
#define ITER 3000

static void *worker(void *arg) {
    (void)arg;
    for (int i = 0; i < ITER; i++) {
        pthread_mutex_lock(&m);
        int k = ++inside;
        if (k > max_inside) max_inside = k;
        long v = total;
        if (i % 3 == 0) sched_yield();      /* give the CPU away while holding the lock */
        total = v + 1;
        inside--;
        pthread_mutex_unlock(&m);
    }
    return 0;
}

static void *try_from_other(void *arg) {
    pthread_mutex_t *mm = arg;
    return (void *)(long)pthread_mutex_trylock(mm);
}

static void *hold_for(void *arg) {
    pthread_mutex_t *mm = arg;
    pthread_mutex_lock(mm);
    struct timespec ts = { 0, 300 * 1000000L };
    nanosleep(&ts, 0);
    pthread_mutex_unlock(mm);
    return 0;
}

int main(void) {
    pthread_t t[NT];
    long t0 = now_ms();
    for (int i = 0; i < NT; i++) pthread_create(&t[i], 0, worker, 0);
    for (int i = 0; i < NT; i++) pthread_join(t[i], 0);
    NOTE("%d threads x %d locked increments with yields inside: total %ld in %ld ms", NT, ITER, total,
         now_ms() - t0);
    CHECK(total == NT * ITER, "total %ld", total);
    CHECK(max_inside == 1, "at most one thread inside: saw %d", max_inside);
    CHECK(m.__lock == 0, "unlocked at the end");

    /* trylock */
    CHECK(pthread_mutex_trylock(&m) == 0, "trylock free");
    void *r;
    pthread_create(&t[0], 0, try_from_other, &m);
    pthread_join(t[0], &r);
    CHECK((long)r == EBUSY, "trylock held by another thread: %ld", (long)r);
    pthread_mutex_unlock(&m);

    /* recursive */
    pthread_mutexattr_t a;
    pthread_mutex_t rm;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&rm, &a);
    CHECK(pthread_mutex_lock(&rm) == 0 && pthread_mutex_lock(&rm) == 0 && pthread_mutex_trylock(&rm) == 0,
          "recursive: lock 3 times");
    pthread_create(&t[0], 0, try_from_other, &rm);
    pthread_join(t[0], &r);
    CHECK((long)r == EBUSY, "recursive held by main: other thread's trylock %ld", (long)r);
    pthread_mutex_unlock(&rm);
    pthread_mutex_unlock(&rm);
    pthread_mutex_unlock(&rm);
    CHECK(rm.__lock == 0, "recursive: free after 3 unlocks");

    /* errorcheck */
    pthread_mutex_t em;
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_ERRORCHECK);
    pthread_mutex_init(&em, &a);
    CHECK(pthread_mutex_lock(&em) == 0, "errorcheck lock");
    CHECK(pthread_mutex_lock(&em) == EDEADLK, "errorcheck relock: EDEADLK");
    CHECK(pthread_mutex_unlock(&em) == 0, "errorcheck unlock");
    CHECK(pthread_mutex_unlock(&em) == EPERM, "errorcheck unlock when not owner: EPERM");

    /* timedlock: another thread holds it for 300 ms; a 100 ms deadline must time out */
    pthread_mutex_t tm = PTHREAD_MUTEX_INITIALIZER;
    pthread_create(&t[0], 0, hold_for, &tm);
    struct timespec sl = { 0, 50 * 1000000L };
    nanosleep(&sl, 0);
    struct timespec dl;
    clock_gettime(CLOCK_REALTIME, &dl);
    dl.tv_nsec += 100 * 1000000L;
    if (dl.tv_nsec >= 1000000000L) { dl.tv_sec++; dl.tv_nsec -= 1000000000L; }
    long s0 = now_ms();
    int rr = pthread_mutex_timedlock(&tm, &dl);
    long waited = now_ms() - s0;
    CHECK(rr == ETIMEDOUT, "timedlock: %d", rr);
    CHECK(waited >= 95 && waited < 260, "timedlock waited %ld ms (100 expected)", waited);
    CHECK(pthread_mutex_lock(&tm) == 0, "lock after the holder released it");
    pthread_mutex_unlock(&tm);
    pthread_join(t[0], 0);
    return th_done("th_mutex");
}
