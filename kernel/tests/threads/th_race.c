/* th_race: the counter race of OSTEP chapter 26. Two threads add 1 to a shared counter N
 * times each. Without a lock, a timer preemption between the load and the store of
 * `counter++` loses updates (rr, mlfq); with a mutex it never does. Under FIFO the kernel
 * never preempts, so nothing is lost even without a lock (the test says so).
 * A few instructions of "work" sit between the load and the store: QEMU's TCG takes
 * interrupts only between its translation blocks (at branches), so without them the timer
 * would never land inside the read-modify-write; on real hardware the window is just
 * narrower. No yield: the preemption is the timer's. */
#include "thlib.h"

static volatile long counter;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static long n_iter;

static void work(void) {
    for (volatile int k = 0; k < 8; k++) ;
}

static void *nolock(void *arg) {
    (void)arg;
    for (long i = 0; i < n_iter; i++) {
        long v = counter;           /* load ... */
        work();
        counter = v + 1;            /* ... store: a preemption in between loses updates */
    }
    return 0;
}

static void *withlock(void *arg) {
    (void)arg;
    for (long i = 0; i < n_iter; i++) {
        pthread_mutex_lock(&lock);
        long v = counter;
        work();
        counter = v + 1;
        pthread_mutex_unlock(&lock);
    }
    return 0;
}

static long run(void *(*fn)(void *), long n) {
    pthread_t a, b;
    n_iter = n;
    counter = 0;
    pthread_create(&a, 0, fn, 0);
    pthread_create(&b, 0, fn, 0);
    pthread_join(a, 0);
    pthread_join(b, 0);
    return counter;
}

int main(int argc, char **argv) {
    const char *pol = th_policy();
    long n = argc > 1 ? atol(argv[1]) : 1000000;
    int lost_once = 0;
    for (int round = 0; round < 3 && !lost_once; round++) {
        long c = run(nolock, n);
        NOTE("without a lock: counter = %ld, expected %ld: %ld updates lost", c, 2 * n, 2 * n - c);
        if (c < 2 * n) lost_once = 1;
        CHECK(c <= 2 * n && c >= n, "counter in range: %ld", c);
    }
    if (!strcmp(pol, "fifo")) CHECK(!lost_once, "FIFO never preempts: nothing may be lost");
    else CHECK(lost_once, "with preemption (%s) the race must lose updates", pol);
    for (int round = 0; round < 3; round++) {
        long c = run(withlock, n / 2);
        NOTE("with a mutex: counter = %ld, expected %ld", c, 2 * (n / 2));
        CHECK(c == 2 * (n / 2), "the mutex lost updates: %ld", c);
    }
    return th_done("th_race");
}
