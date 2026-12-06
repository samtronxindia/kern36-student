/* th_exit: how a multi-threaded process ends.
 *   exit(2) of one thread (pthread_exit, or returning from the start function) ends only
 *   that thread; exit_group (exit(), returning from main) ends every thread; a fatal
 *   signal in one thread ends the process with that signal; kill() of the process kills
 *   all its threads, even those asleep in the kernel; the main thread may pthread_exit and
 *   the process lives until its last thread ends (status 0). Each case runs in a child
 *   process so that the parent can check its wait status. */
#include "thlib.h"

static int pfd[2];
static volatile long spins;

static void *spinner(void *arg) { (void)arg; for (;;) spins++; return 0; }
static void *reader(void *arg) { (void)arg; char c; read(pfd[0], &c, 1); return 0; }
static void *sleeper(void *arg) { (void)arg; for (;;) sleep(10); return 0; }
static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static void *cwaiter(void *arg) {
    (void)arg;
    pthread_mutex_lock(&m);
    for (;;) pthread_cond_wait(&cv, &m);
    return 0;
}
static void *exiter(void *arg) {
    struct timespec ts = { 0, 50 * 1000000L };
    nanosleep(&ts, 0);
    exit((int)(long)arg);                   /* exit_group: the whole process */
}
static void *segv(void *arg) {
    struct timespec ts = { 0, 30 * 1000000L };
    nanosleep(&ts, 0);
    *(volatile int *)arg = 1;               /* NULL */
    return 0;
}
static void *late(void *arg) {
    struct timespec ts = { 0, (long)arg * 1000000L };
    nanosleep(&ts, 0);
    printf("  the last thread ends after main's pthread_exit\n");
    fflush(stdout);
    return 0;
}
static void *thread_only(void *arg) {
    (void)arg;
    pthread_exit((void *)9L);
}

static void start(void *(*fn)(void *), void *arg) {
    pthread_t t;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&t, &a, fn, arg)) { printf("create failed\n"); _exit(99); }
}

/* Run scenario `which` in a child; return its wait status. */
static int scenario(int which, long *ms) {
    long t0 = now_ms();
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        pipe(pfd);
        switch (which) {
        case 1:     /* exit(3) in a thread while others spin, read, sleep, wait */
            start(spinner, 0); start(reader, 0); start(sleeper, 0); start(cwaiter, 0);
            start(exiter, (void *)3L);
            for (;;) pause();
        case 2:     /* a fatal signal in one thread */
            start(spinner, 0); start(reader, 0); start(segv, 0);
            for (;;) pause();
        case 3:     /* the main thread returns from main (exit_group) with threads running */
            start(spinner, 0); start(reader, 0); start(cwaiter, 0);
            { struct timespec ts = { 0, 50 * 1000000L }; nanosleep(&ts, 0); }
            exit(4);                    /* what returning from main does */
        case 4:     /* main pthread_exits; the process ends with its last thread: status 0 */
            start(late, (void *)200L);
            pthread_exit(0);
        case 5: {   /* a thread's own exit leaves the process alone */
            pthread_t t;
            void *r;
            pthread_create(&t, 0, thread_only, 0);
            pthread_join(t, &r);
            _exit((long)r == 9 ? 5 : 50);
        }
        case 6:     /* killed from outside with threads asleep everywhere */
            start(reader, 0); start(sleeper, 0); start(cwaiter, 0); start(spinner, 0);
            for (;;) pause();
        }
        _exit(98);
    }
    int st = 0;
    if (which == 4) {
        struct timespec ts = { 0, 80 * 1000000L };
        nanosleep(&ts, 0);
        CHECK(waitpid(pid, &st, WNOHANG) == 0, "main thread gone, process still alive");
        CHECK(kill(pid, 0) == 0, "kill(pid, 0) finds the process");
    }
    if (which == 6) {
        struct timespec ts = { 0, 100 * 1000000L };
        nanosleep(&ts, 0);
        kill(pid, SIGTERM);
    }
    waitpid(pid, &st, 0);
    *ms = now_ms() - t0;
    return st;
}

int main(void) {
    long ms;
    int st = scenario(1, &ms);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 3, "exit(3) in a thread: status %#x", st);
    NOTE("exit(3) in one thread ended 5 threads (spinning, reading a pipe, sleeping, in cond_wait) in %ld ms", ms);
    st = scenario(2, &ms);
    CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV, "SIGSEGV in a thread: status %#x", st);
    NOTE("a NULL write in one thread killed the whole process with SIGSEGV (%ld ms)", ms);
    st = scenario(3, &ms);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 4, "return from main: status %#x", st);
    st = scenario(4, &ms);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "pthread_exit in main: status %#x", st);
    CHECK(ms >= 190, "the process lived until its last thread ended: %ld ms", ms);
    st = scenario(5, &ms);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 5, "thread exit only: status %#x", st);
    st = scenario(6, &ms);
    CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM, "SIGTERM to the process: status %#x", st);
    return th_done("th_exit");
}
