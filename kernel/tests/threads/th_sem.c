/* th_sem: semaphores (OSTEP chapter 31). As a lock (initial value 1), for ordering (a
 * parent waits for a child thread, value 0), counting, trywait, timedwait with a
 * time-out, and a process-shared semaphore in MAP_SHARED memory between two processes. */
#include "thlib.h"

static sem_t s, done;
static volatile long counter;

static void *locker(void *arg) {
    (void)arg;
    for (int i = 0; i < 5000; i++) {
        sem_wait(&s);
        long v = counter;
        if (i % 7 == 0) sched_yield();
        counter = v + 1;
        sem_post(&s);
    }
    return 0;
}

static void *child(void *arg) {
    (void)arg;
    NOTE("child thread runs");
    sem_post(&done);
    return 0;
}

int main(void) {
    pthread_t t[3];
    sem_init(&s, 0, 1);
    for (int i = 0; i < 3; i++) pthread_create(&t[i], 0, locker, 0);
    for (int i = 0; i < 3; i++) pthread_join(t[i], 0);
    CHECK(counter == 15000, "binary semaphore as a lock: %ld", counter);

    sem_init(&done, 0, 0);
    pthread_create(&t[0], 0, child, 0);
    sem_wait(&done);                        /* the parent waits for the child (Fig. 31.6) */
    NOTE("parent: child signalled");
    pthread_join(t[0], 0);

    sem_t c;
    sem_init(&c, 0, 3);
    int v;
    CHECK(sem_trywait(&c) == 0 && sem_trywait(&c) == 0 && sem_trywait(&c) == 0, "count 3");
    CHECK(sem_trywait(&c) == -1 && errno == EAGAIN, "trywait at 0: EAGAIN");
    sem_post(&c);
    sem_getvalue(&c, &v);
    CHECK(v == 1, "value after post: %d", v);
    sem_wait(&c);

    struct timespec dl;
    clock_gettime(CLOCK_REALTIME, &dl);
    dl.tv_nsec += 150 * 1000000L;
    if (dl.tv_nsec >= 1000000000L) { dl.tv_sec++; dl.tv_nsec -= 1000000000L; }
    long t0 = now_ms();
    int r = sem_timedwait(&c, &dl);
    long el = now_ms() - t0;
    CHECK(r == -1 && errno == ETIMEDOUT, "timedwait: %d errno %d", r, errno);
    CHECK(el >= 145 && el < 350, "timedwait after %ld ms (150 expected)", el);

    /* process-shared, across fork */
    sem_t *ps = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(ps != MAP_FAILED, "mmap shared");
    sem_init(ps, 1, 0);
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        struct timespec ts = { 0, 50 * 1000000L };
        nanosleep(&ts, 0);
        sem_post(ps);
        _exit(0);
    }
    t0 = now_ms();
    CHECK(sem_wait(ps) == 0, "shared sem_wait");
    NOTE("a semaphore in MAP_SHARED memory woke the parent %ld ms after fork", now_ms() - t0);
    int st;
    waitpid(pid, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "child status");
    return th_done("th_sem");
}
