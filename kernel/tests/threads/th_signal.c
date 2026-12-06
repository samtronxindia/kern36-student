/* th_signal: signals and threads. Handlers belong to the process; the mask is per thread.
 * A signal sent to the process (kill) runs its handler in a thread that does not block
 * it; pthread_kill reaches one chosen thread; a handler installed by one thread is the
 * other threads' too; SIGKILL needs no handler. */
#include "thlib.h"

static volatile pid_t ran_in[65];
static volatile int hits[65];
static void handler(int sig) { ran_in[sig] = gettid(); hits[sig]++; }
static volatile int stop;
static volatile pid_t worker_tid;
static sem_t ready;

static void *worker(void *arg) {
    (void)arg;
    worker_tid = gettid();
    sem_post(&ready);
    while (!stop) sched_yield();
    return 0;
}
static void *installer(void *arg) {
    (void)arg;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = handler;
    sigaction(SIGUSR2, &sa, 0);
    return 0;
}

int main(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = handler;
    sigaction(SIGUSR1, &sa, 0);
    sem_init(&ready, 0, 0);
    pthread_t t;
    pthread_create(&t, 0, worker, 0);
    sem_wait(&ready);
    /* main blocks SIGUSR1: a SIGUSR1 to the PROCESS must run in the worker */
    sigset_t s;
    sigemptyset(&s);
    sigaddset(&s, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &s, 0);
    kill(getpid(), SIGUSR1);
    for (int i = 0; i < 200 && !hits[SIGUSR1]; i++) { struct timespec ts = { 0, 1000000L }; nanosleep(&ts, 0); }
    CHECK(hits[SIGUSR1] == 1 && ran_in[SIGUSR1] == worker_tid,
          "process signal ran in the thread that does not block it (%d in %d, worker %d)",
          hits[SIGUSR1], ran_in[SIGUSR1], worker_tid);
    pthread_sigmask(SIG_UNBLOCK, &s, 0);
    /* a handler installed by another thread */
    pthread_t i2;
    pthread_create(&i2, 0, installer, 0);
    pthread_join(i2, 0);
    pthread_kill(t, SIGUSR2);
    for (int i = 0; i < 200 && !hits[SIGUSR2]; i++) { struct timespec ts = { 0, 1000000L }; nanosleep(&ts, 0); }
    CHECK(hits[SIGUSR2] == 1 && ran_in[SIGUSR2] == worker_tid,
          "pthread_kill: the handler another thread installed ran in the target (%d in %d)",
          hits[SIGUSR2], ran_in[SIGUSR2]);
    pthread_kill(pthread_self(), SIGUSR2);
    CHECK(hits[SIGUSR2] == 2 && ran_in[SIGUSR2] == gettid(), "pthread_kill to oneself");
    stop = 1;
    pthread_join(t, 0);
    return th_done("th_signal");
}
