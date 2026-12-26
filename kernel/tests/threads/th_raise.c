/* th_raise: raise() signals the calling THREAD (POSIX: pthread_kill(pthread_self(), sig)).
 * A thread blocks SIGUSR1, raises it and unblocks it: the handler runs in that thread before
 * pthread_sigmask returns. With a process-directed raise, the main thread, asleep in
 * pthread_join and not blocking the signal, took it instead. */
#include "thlib.h"

static volatile pid_t ran_in;
static volatile int runs;
static void on_sig(int s) { (void)s; ran_in = gettid(); runs++; }

static void *worker(void *a) {
    (void)a;
    struct timespec t = { 0, 100 * 1000000L };
    nanosleep(&t, 0);                                   /* main is in pthread_join now */
    sigset_t s, none;
    sigemptyset(&s);
    sigemptyset(&none);
    sigaddset(&s, SIGUSR1);
    CHECK(raise(SIGUSR1) == 0 && runs == 1 && ran_in == gettid(), "unblocked: runs %d, in %d", runs, ran_in);
    pthread_sigmask(SIG_BLOCK, &s, 0);
    CHECK(raise(SIGUSR1) == 0, "raise while blocked");
    nanosleep(&t, 0);
    CHECK(runs == 1, "blocked: stays pending, nobody else takes it (runs %d)", runs);
    pthread_sigmask(SIG_SETMASK, &none, 0);
    CHECK(runs == 2 && ran_in == gettid(), "unblocking runs it here: runs %d, in %d", runs, ran_in);
    return 0;
}

int main(void) {
    signal(SIGUSR1, on_sig);
    CHECK(raise(SIGUSR1) == 0 && runs == 1 && ran_in == getpid(), "one thread: runs %d", runs);
    errno = 0;
    CHECK(raise(1000) == -1 && errno == EINVAL, "bad signal: errno %d", errno);
    runs = 0;
    pthread_t t;
    pthread_create(&t, 0, worker, 0);
    pthread_join(t, 0);
    CHECK(runs == 2, "runs %d", runs);
    /* abort() in a second thread ends the process with SIGABRT */
    fflush(stdout);
    pid_t p = fork();
    if (p == 0) {
        pthread_create(&t, 0, (void *(*)(void *))abort, 0);
        pthread_join(t, 0);
        _exit(0);
    }
    int st = 0;
    CHECK(waitpid(p, &st, 0) == p && WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT, "abort: status %#x", st);
    return th_done("th_raise");
}
