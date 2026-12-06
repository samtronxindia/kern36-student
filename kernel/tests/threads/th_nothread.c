/* th_nothread: pthread functions in a program that has not created a thread (yet). Before
 * the first pthread_create the FS base is 0, so the C library must not read the thread
 * pointer (%fs:0) then (review finding 3: the compiler hoisted that read above the
 * "are there threads?" test in pthread_self, pthread_exit, pthread_join, the recursive and
 * errorcheck mutex paths, thread-specific data and pthread_cond_wait: SIGSEGV at address 0).
 * Each case runs in its own child, before any thread exists; then the same calls once a
 * thread has been created. Also: destroying a condition variable right after a broadcast
 * (nit: pthread_cond_destroy returned EBUSY while woken waiters were still counted). */
#include "thlib.h"

static pthread_mutex_t cm = PTHREAD_MUTEX_INITIALIZER;

static int run_case(int k) {
    switch (k) {
    case 0: return pthread_self() && pthread_equal(pthread_self(), pthread_self()) ? 0 : 2;
    case 1: {
        pthread_mutex_t m;
        pthread_mutexattr_t a;
        pthread_mutexattr_init(&a);
        pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
        pthread_mutex_init(&m, &a);
        if (pthread_mutex_lock(&m) || pthread_mutex_lock(&m) || pthread_mutex_trylock(&m)) return 2;
        pthread_mutex_unlock(&m); pthread_mutex_unlock(&m); pthread_mutex_unlock(&m);
        return m.__lock == 0 ? 0 : 3;
    }
    case 2: {
        pthread_mutex_t m;
        pthread_mutexattr_t a;
        pthread_mutexattr_init(&a);
        pthread_mutexattr_settype(&a, PTHREAD_MUTEX_ERRORCHECK);
        pthread_mutex_init(&m, &a);
        if (pthread_mutex_lock(&m) || pthread_mutex_lock(&m) != EDEADLK) return 2;
        struct timespec dl = { 0, 0 };
        if (pthread_mutex_timedlock(&m, &dl) != EDEADLK) return 3;
        return pthread_mutex_unlock(&m) == 0 && pthread_mutex_unlock(&m) == EPERM ? 0 : 4;
    }
    case 3: {
        pthread_key_t key;
        if (pthread_key_create(&key, 0)) return 2;
        if (pthread_setspecific(key, &key)) return 3;
        return pthread_getspecific(key) == &key ? 0 : 4;
    }
    case 4: {
        pthread_cond_t c = PTHREAD_COND_INITIALIZER;
        struct timespec dl;
        clock_gettime(CLOCK_REALTIME, &dl);
        dl.tv_nsec += 20 * 1000000L;
        if (dl.tv_nsec >= 1000000000L) { dl.tv_sec++; dl.tv_nsec -= 1000000000L; }
        pthread_mutex_lock(&cm);
        int r = pthread_cond_timedwait(&c, &cm, &dl);
        pthread_mutex_unlock(&cm);
        return r == ETIMEDOUT ? 0 : 2;
    }
    case 5: return pthread_join(pthread_self(), 0) == EDEADLK ? 0 : 2;
    case 6: { errno = 0; close(-1); return errno == EBADF ? 0 : 2; }
    case 7: { sem_t s; sem_init(&s, 0, 1); sem_wait(&s); sem_post(&s); return 0; }
    case 8: pthread_exit(0);                        /* no thread: the process ends, status 0 */
    }
    return 9;
}
#define NCASES 9
static const char *what[NCASES] = { "pthread_self", "recursive mutex", "errorcheck mutex and timedlock",
    "thread-specific data", "cond_timedwait", "join of oneself", "errno", "semaphore", "pthread_exit in main" };

static void *nothing(void *a) { return a; }

/* broadcast to N waiters, then destroy and reuse the memory at once */
static pthread_cond_t *dc;
static pthread_mutex_t dm = PTHREAD_MUTEX_INITIALIZER;
static int go, ready;
static void *dwaiter(void *a) {
    (void)a;
    pthread_mutex_lock(&dm);
    ready++;
    while (!go) pthread_cond_wait(dc, &dm);
    pthread_mutex_unlock(&dm);
    return 0;
}

int main(void) {
    for (int pass = 0; pass < 2; pass++) {
        if (pass == 1) {                            /* the same with threads in the process */
            pthread_t t;
            pthread_create(&t, 0, nothing, 0);
            pthread_join(t, 0);
        }
        for (int k = 0; k < NCASES; k++) {
            if (pass == 1 && k == 8) continue;
            fflush(stdout);
            pid_t c = fork();
            if (c == 0) _exit(run_case(k));
            int st;
            waitpid(c, &st, 0);
            CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "%s %s: status %#x", what[k],
                  pass ? "with threads" : "before any thread", st);
        }
    }
    /* cond destroy right after a broadcast */
    for (int round = 0; round < 50; round++) {
        dc = malloc(sizeof *dc);
        pthread_cond_init(dc, 0);
        go = ready = 0;
        pthread_t t[3];
        for (int i = 0; i < 3; i++) pthread_create(&t[i], 0, dwaiter, 0);
        for (;;) {
            pthread_mutex_lock(&dm);
            int r = ready;
            pthread_mutex_unlock(&dm);
            if (r == 3) break;
            sched_yield();
        }
        pthread_mutex_lock(&dm);
        go = 1;
        pthread_cond_broadcast(dc);
        int d = pthread_cond_destroy(dc);
        pthread_mutex_unlock(&dm);
        if (d) { CHECK(d == 0, "round %d: pthread_cond_destroy right after broadcast: %d", round, d); break; }
        memset(dc, 0x5a, sizeof *dc);              /* reuse the memory at once (POSIX allows) */
        free(dc);
        for (int i = 0; i < 3; i++) pthread_join(t[i], 0);
    }
    NOTE("50 rounds: broadcast, destroy, reuse of the condition variable's memory");
    return th_done("th_nothread");
}
