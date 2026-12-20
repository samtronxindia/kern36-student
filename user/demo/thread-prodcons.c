/* thread-prodcons - the bounded buffer with a mutex and condition variables (and its bugs)
 *
 *   thread-prodcons [-m ok|if|onecv] [-n ITEMS] [-c CONSUMERS] [-w MS]
 *     -m ok      correct (Figure 30.12): `while` loops and two condition variables
 *     -m if      broken (Figure 30.8, problem 1): `if` instead of `while`
 *     -m onecv   broken (Figure 30.10): `while`, but ONE condition variable for both sides
 *
 * What it shows: OSTEP chapter 30. One producer puts ITEMS numbers into a ONE-slot buffer,
 * CONSUMERS (default 2) threads take them out. A thread that cannot go on sleeps on a
 * condition variable: the producer while the slot is full (cond `empty`), a consumer
 * while it is empty (cond `fill`). pthread_cond_signal only makes the sleeper READY
 * (Mesa semantics): by the time it runs, another thread may have changed the buffer again.
 *   -m if: a consumer is woken, but before it runs the OTHER consumer takes the item; the
 *     first one does not re-check (an `if`) and finds the buffer EMPTY. The demo detects
 *     it and says so (the book's code would assert or read garbage).
 *   -m onecv: a consumer that took an item signals the one condition variable to wake the
 *     producer, but wakes the OTHER consumer instead; it sees an empty buffer and sleeps
 *     again; now producer and consumers ALL sleep and nobody is left to signal. A watchdog
 *     thread notices that nothing moved for 2 s, says so, and ends the program, so the
 *     machine is never stuck.
 * The consumers "work" on each item outside the lock for -w MS milliseconds of CPU time
 * (default 15, more than one 10 ms time slice), so the timer preempts them in the middle
 * and the interleavings above really happen.
 *
 * Run it under:   lockwatch /usr/demo/thread-prodcons -n 10              (correct: who sleeps, who wakes whom)
 *                 lockwatch -s 300 /usr/demo/thread-prodcons -m onecv -n 50   (slow motion into the hang)
 *                 thread-prodcons -m if -n 40                  (count the empty-buffer wake-ups)
 * Point at: "sleeps on condition variable fill until another thread signals it",
 * "signals condition variable empty: wakes ...", and in -m onecv the consumer waking the
 * other consumer, then three sleepers and silence. */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int buffer, count;                       /* the one slot */
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t empty = PTHREAD_COND_INITIALIZER, fill = PTHREAD_COND_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;   /* -m onecv: the only one */
static enum { OK, IF, ONECV } mode = OK;
static int items = 20, nconsumers = 2, work_ms = 15;
static volatile long progress;                  /* items moved: the watchdog looks at it */
static volatile int finished;
static long empty_gets;

static void put(int v) { buffer = v; count = 1; }
static int get(int who) {
    if (count == 0) {                           /* only possible with -m if */
        if (!empty_gets++)
            printf("consumer %d was woken, did not re-check (an `if`), and found the buffer EMPTY: "
                   "another consumer took the item first\n", who);
        return -2;
    }
    count = 0;
    return buffer;
}

/* Use about ms milliseconds of this thread's CPU time (longer than a 10 ms time slice, so
 * the timer preempts the consumer in the middle of its work). */
static void spin(int ms) {
    struct timespec a, b;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &a);
    do clock_gettime(CLOCK_THREAD_CPUTIME_ID, &b);
    while ((b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000 < ms);
}

static void *producer(void *arg) {
    (void)arg;
    for (int i = 0; i <= items; i++) {
        int v = i < items ? i : -1;             /* -1: "no more items" (once per consumer) */
        for (int rep = 0; rep < (v < 0 ? nconsumers : 1); rep++) {
            pthread_mutex_lock(&mutex);
            if (mode == ONECV) {
                while (count == 1) pthread_cond_wait(&cond, &mutex);
                put(v);
                pthread_cond_signal(&cond);
            } else {
                if (mode == IF) { if (count == 1) pthread_cond_wait(&empty, &mutex); }
                else while (count == 1) pthread_cond_wait(&empty, &mutex);
                put(v);
                pthread_cond_signal(&fill);
            }
            pthread_mutex_unlock(&mutex);
        }
    }
    return NULL;
}

static void *consumer(void *arg) {
    int me = (int)(long)arg;
    long got = 0;
    for (;;) {
        pthread_mutex_lock(&mutex);
        int v;
        if (mode == ONECV) {
            while (count == 0) pthread_cond_wait(&cond, &mutex);
            v = get(me);
            pthread_cond_signal(&cond);         /* meant for the producer ... */
        } else {
            if (mode == IF) { if (count == 0) pthread_cond_wait(&fill, &mutex); }
            else while (count == 0) pthread_cond_wait(&fill, &mutex);
            v = get(me);
            pthread_cond_signal(&empty);
        }
        pthread_mutex_unlock(&mutex);
        if (v == -1) break;
        if (v >= 0) { got++; progress++; }
        spin(work_ms);                          /* use the item (outside the lock) */
    }
    return (void *)got;
}

static void *watchdog(void *arg) {
    (void)arg;
    long last = -1, still = 0;
    while (!finished) {
        struct timespec ts = { 0, 250 * 1000000L };
        nanosleep(&ts, NULL);
        if (progress != last) { last = progress; still = 0; continue; }
        if (++still == 8) {
            if (mode == ONECV)
                printf("STUCK: nothing moved for 2 s after %ld items. The producer and every consumer are "
                       "asleep on the one condition variable: a consumer's signal woke another consumer "
                       "instead of the producer, and nobody is left to signal. Ending the program.\n", progress);
            else
                printf("STUCK: nothing moved for 2 s after %ld items: a thread woke without re-checking and "
                       "an item was overwritten or taken twice, so a consumer waits for ever. Ending the "
                       "program.\n", progress);
            fflush(stdout);
            exit(1);
        }
    }
    return NULL;
}

int main(int argc, char **argv) {
    int c;
    while ((c = getopt(argc, argv, "m:n:c:w:")) != -1) {
        if (c == 'm') mode = !strcmp(optarg, "if") ? IF : !strcmp(optarg, "onecv") ? ONECV : OK;
        else if (c == 'n') items = atoi(optarg);
        else if (c == 'c') nconsumers = atoi(optarg);
        else if (c == 'w') work_ms = atoi(optarg);
        else { fprintf(stderr, "usage: thread-prodcons [-m ok|if|onecv] [-n ITEMS] [-c CONSUMERS] [-w MS]\n"); return 2; }
    }
    if (nconsumers < 1 || nconsumers > 8) nconsumers = 2;
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("1 producer, %d consumers, %d items, one-slot buffer: %s\n", nconsumers, items,
           mode == OK ? "while loops, two condition variables (correct)" :
           mode == IF ? "`if` instead of `while` (broken)" : "one condition variable (broken)");
    pthread_t p, w, cs[8];
    pthread_create(&w, NULL, watchdog, NULL);
    for (int i = 0; i < nconsumers; i++) pthread_create(&cs[i], NULL, consumer, (void *)(long)(i + 1));
    pthread_create(&p, NULL, producer, NULL);
    pthread_join(p, NULL);
    long total = 0;
    for (int i = 0; i < nconsumers; i++) {
        void *got;
        pthread_join(cs[i], &got);
        printf("consumer %d took %ld items\n", i + 1, (long)got);
        total += (long)got;
    }
    finished = 1;
    pthread_join(w, NULL);
    if (empty_gets) printf("%ld times a consumer found the buffer empty after being woken: the `if` must be "
                           "a `while` (Mesa semantics)\n", empty_gets);
    printf("%ld of %d items consumed%s\n", total, items, total == items ? "" : " (items were lost or the run was cut short)");
    return 0;
}
