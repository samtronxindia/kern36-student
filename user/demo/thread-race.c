/* thread-race - two threads, one counter: updates get LOST (real pthreads)
 *
 *   thread-race [-l] [-n COUNT] [-t THREADS]    default: 2 threads x 1000000, no lock
 *
 * What it shows: OSTEP chapter 26 (Figure 26.6, a race condition) and 28 (a lock). Each
 * thread runs `counter = counter + 1` COUNT times. That is three machine steps: load the
 * counter into a register, add 1, store it back. The timer interrupt can preempt a thread
 * between the load and the store; the other thread then runs, adds its updates, and when
 * the first one resumes it stores its stale value: those updates are LOST. With -l every
 * update is inside pthread_mutex_lock/unlock and the total is always right. (A few
 * instructions of "work" between the load and the store make the window wide enough to be
 * hit in QEMU, which only takes interrupts between translated blocks.)
 *
 * Run it under:   lockwatch /usr/demo/thread-race -l -n 20000   (each time a thread must WAIT for the
 *                 mutex and is woken by the other's unlock; counter_lock is the mutex)
 *                 top -H, or ps -L in a second console (the two threads, each with its pid:tid)
 *                 narrate -k run,stop /usr/demo/thread-race -n 200000   (the timer preempting threads)
 *                 sched=fifo on the kernel command line: FIFO never preempts, nothing is lost
 * Point at: without -l the total is far below the expected value and differs from run to
 * run (it depends on where the timer interrupts land). With -l, lockwatch shows the
 * contention: "must WAIT for mutex counter_lock: another thread holds it", then
 * "releases mutex counter_lock and wakes ...". An uncontended lock costs no system call,
 * so only those moments appear. */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static volatile long counter;
static pthread_mutex_t counter_lock = PTHREAD_MUTEX_INITIALIZER;
static long count = 1000000;
static int use_lock;

static void work(void) {               /* a few instructions between the load and the store */
    for (volatile int k = 0; k < 8; k++) ;
}

static void *adder(void *arg) {
    (void)arg;
    for (long i = 0; i < count; i++) {
        if (use_lock) pthread_mutex_lock(&counter_lock);
        long v = counter;               /* 1. load */
        work();                         /* 2. add (the timer may interrupt here) */
        counter = v + 1;                /* 3. store */
        if (use_lock) pthread_mutex_unlock(&counter_lock);
    }
    return 0;
}

int main(int argc, char **argv) {
    int nthreads = 2, c;
    while ((c = getopt(argc, argv, "ln:t:")) != -1) {
        if (c == 'l') use_lock = 1;
        else if (c == 'n') count = atol(optarg);
        else if (c == 't') nthreads = atoi(optarg);
        else { fprintf(stderr, "usage: thread-race [-l] [-n COUNT] [-t THREADS]\n"); return 2; }
    }
    if (count < 1) count = 1;
    if (nthreads < 1 || nthreads > 16) nthreads = 2;
    printf("%d threads each add 1 to a shared counter %ld times, %s\n", nthreads, count,
           use_lock ? "with a mutex" : "without a lock");
    pthread_t t[16];
    for (int i = 0; i < nthreads; i++) pthread_create(&t[i], NULL, adder, NULL);
    for (int i = 0; i < nthreads; i++) pthread_join(t[i], NULL);
    long want = (long)nthreads * count;
    if (counter == want) printf("counter = %ld, expected %ld: no update lost\n", counter, want);
    else printf("counter = %ld, expected %ld: %ld updates were LOST (a race condition)\n", counter, want,
                want - counter);
    return 0;
}
