/* th_create: pthread_create/join of 1, 2, 8 and 64 threads, return values, pthread_self,
 * getpid (the same in every thread) and gettid (different), arguments, a thread creating
 * threads, and pthread_once. */
#include "thlib.h"

static pid_t main_pid;
static int ids[64];
static pid_t tids[64];
static volatile int once_count;
static pthread_once_t once = PTHREAD_ONCE_INIT;
static void once_fn(void) { once_count++; }

static void *worker(void *arg) {
    int i = (int)(long)arg;
    ids[i] = i;
    tids[i] = gettid();
    pthread_once(&once, once_fn);
    if (getpid() != main_pid) return (void *)-1L;
    return (void *)(long)(i * 1000 + 7);
}

static void *nested(void *arg) {
    (void)arg;
    pthread_t t;
    if (pthread_create(&t, 0, worker, (void *)3L)) return (void *)-2L;
    void *r;
    pthread_join(t, &r);
    return r;
}

static sem_t det_sem;
static void *det_worker(void *arg) {
    *(int *)arg = 1;
    sem_post(&det_sem);
    return 0;
}
static void *slow_worker(void *arg) {
    struct timespec ts = { 0, 50 * 1000000L };
    nanosleep(&ts, 0);
    *(int *)arg = 2;
    sem_post(&det_sem);
    return 0;
}

static void *self_check(void *arg) {
    pthread_t *out = arg;
    *out = pthread_self();
    return 0;
}

static void run(int n) {
    pthread_t t[64];
    memset(ids, 0xff, sizeof ids);
    memset(tids, 0, sizeof tids);
    int ok = 0;
    for (int i = 0; i < n; i++) ok += pthread_create(&t[i], 0, worker, (void *)(long)i) == 0;
    CHECK(ok == n, "created %d of %d", ok, n);
    int good = 0;
    for (int i = 0; i < n; i++) {
        void *r = 0;
        if (pthread_join(t[i], &r) == 0 && (long)r == i * 1000 + 7 && ids[i] == i) good++;
    }
    CHECK(good == n, "%d of %d threads returned the right value", good, n);
    int distinct = 1;
    for (int i = 0; i < n; i++) {
        if (tids[i] == main_pid || tids[i] <= 0) distinct = 0;
        for (int j = 0; j < i; j++) if (tids[i] == tids[j]) distinct = 0;
    }
    CHECK(distinct, "thread ids are distinct and differ from the process id");
    NOTE("%d threads: created, joined, results correct", n);
}

int main(void) {
    main_pid = getpid();
    CHECK(gettid() == main_pid, "main thread: gettid %d == getpid %d", gettid(), main_pid);
    run(1);
    run(2);
    run(8);
    run(64);
    CHECK(once_count == 1, "pthread_once ran %d times", once_count);
    pthread_t t, seen = 0;
    void *r;
    CHECK(pthread_create(&t, 0, nested, 0) == 0, "create nested");
    CHECK(pthread_join(t, &r) == 0 && (long)r == 3007, "a thread created and joined a thread: %ld", (long)r);
    CHECK(pthread_create(&t, 0, self_check, &seen) == 0, "create");
    pthread_join(t, 0);
    CHECK(pthread_equal(seen, t) && !pthread_equal(seen, pthread_self()), "pthread_self in the thread");
    CHECK(pthread_join(pthread_self(), 0) == EDEADLK, "joining oneself is EDEADLK");
    pthread_attr_t a;
    pthread_attr_init(&a);
    CHECK(pthread_attr_setstacksize(&a, 64 * 1024) == 0, "stack size");
    CHECK(pthread_create(&t, &a, worker, (void *)5L) == 0 && pthread_join(t, &r) == 0 && (long)r == 5007,
          "small stack");
    /* detached: created detached, and detached while running */
    sem_init(&det_sem, 0, 0);
    int flag1 = 0, flag2 = 0;
    pthread_attr_t d;
    pthread_attr_init(&d);
    pthread_attr_setdetachstate(&d, PTHREAD_CREATE_DETACHED);
    CHECK(pthread_create(&t, &d, det_worker, &flag1) == 0, "create detached");
    sem_wait(&det_sem);
    CHECK(flag1 == 1, "the detached thread ran");
    CHECK(pthread_create(&t, 0, slow_worker, &flag2) == 0, "create joinable");
    CHECK(pthread_detach(t) == 0, "detach a running thread");
    sem_wait(&det_sem);
    CHECK(flag2 == 2, "the thread detached while running finished");
    NOTE("detached threads ran and cleaned up after themselves");
    return th_done("th_create");
}
