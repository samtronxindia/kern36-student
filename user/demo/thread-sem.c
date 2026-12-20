/* thread-sem - semaphores: ordering, and the bounded buffer with three semaphores
 *
 *   thread-sem               a parent thread waits for its child with a semaphore
 *   thread-sem -b [-n N]     producer/consumer: semaphores empty, full and a mutex (N items)
 *
 * What it shows: OSTEP chapter 31. A semaphore is an integer with two operations:
 * sem_wait decrements it and, if it was 0, sleeps until somebody posts; sem_post
 * increments it and wakes one sleeper. Initialized to 0 it is a "the event has happened"
 * signal (Figure 31.6: the parent waits for the child thread, whichever runs first). For
 * the bounded buffer (Figure 31.12) `empty` counts the free slots (starts at MAX), `full`
 * the used ones (starts at 0), and a binary semaphore (starts at 1) is the lock around
 * put/get. The order matters: wait on empty/full BEFORE taking the lock (Figure 31.11's
 * other order deadlocks).
 *
 * Run it under:   lockwatch /usr/demo/thread-sem -b -n 50      (waits on semaphore empty / full, posts)
 * Point at: the producer "must WAIT on semaphore empty: its value is 0" when the buffer is
 * full, and is woken by the consumer's "posts semaphore empty". */
#include <pthread.h>
#include <semaphore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MAX 4
static sem_t done;
static sem_t empty, full, mutex;
static int buffer[MAX], fill_i, use_i;
static int loops = 20;

static void *child(void *arg) {
    (void)arg;
    printf("child: running\n");
    sem_post(&done);                        /* "I am done" */
    return NULL;
}

static void put(int v) { buffer[fill_i] = v; fill_i = (fill_i + 1) % MAX; }
static int get(void) { int v = buffer[use_i]; use_i = (use_i + 1) % MAX; return v; }

static void *producer(void *arg) {
    (void)arg;
    for (int i = 0; i < loops; i++) {
        sem_wait(&empty);                   /* a free slot (sleeps while the buffer is full) */
        sem_wait(&mutex);
        put(i);
        sem_post(&mutex);
        sem_post(&full);                    /* one more item for the consumer */
    }
    return NULL;
}

static void *consumer(void *arg) {
    (void)arg;
    long sum = 0;
    for (int i = 0; i < loops; i++) {
        sem_wait(&full);
        sem_wait(&mutex);
        int v = get();
        sem_post(&mutex);
        sem_post(&empty);
        sum += v;
        struct timespec slow = { 0, 2 * 1000000L };   /* a slow consumer: the buffer fills up */
        nanosleep(&slow, NULL);
    }
    return (void *)sum;
}

int main(int argc, char **argv) {
    int buf = 0, c;
    while ((c = getopt(argc, argv, "bn:")) != -1) {
        if (c == 'b') buf = 1;
        else if (c == 'n') loops = atoi(optarg);
        else { fprintf(stderr, "usage: thread-sem [-b [-n N]]\n"); return 2; }
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    pthread_t t;
    if (!buf) {
        sem_init(&done, 0, 0);              /* 0: "the child has not finished yet" */
        printf("parent: begin\n");
        pthread_create(&t, NULL, child, NULL);
        sem_wait(&done);                    /* sleeps unless the child has already posted */
        printf("parent: end (the child posted the semaphore)\n");
        pthread_join(t, NULL);
        return 0;
    }
    sem_init(&empty, 0, MAX);
    sem_init(&full, 0, 0);
    sem_init(&mutex, 0, 1);
    printf("producer and consumer, %d items through a %d-slot buffer, three semaphores\n", loops, MAX);
    pthread_t p;
    pthread_create(&p, NULL, producer, NULL);
    pthread_create(&t, NULL, consumer, NULL);
    void *sum;
    pthread_join(p, NULL);
    pthread_join(t, &sum);
    long want = (long)loops * (loops - 1) / 2;
    printf("consumer received items summing to %ld (expected %ld): %s\n", (long)sum, want,
           (long)sum == want ? "nothing lost or duplicated" : "WRONG");
    return 0;
}
