/* mt_pthread: a static program built with musl-gcc -static -pthread on the host, i.e. a real
 * Linux C library's threads, as an ABI conformance check of kern36's clone, futex,
 * set_tid_address and exit (like m_proc.c for processes). It uses __thread (TLS through
 * FS base), errno per thread, mutexes, condition variables (musl requeues waiters with
 * FUTEX_REQUEUE), semaphores, join, detach and pthread_exit. */
#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/syscall.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("  FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static __thread int tls_value = 7;
static __thread char tls_buf[64];
static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static long counter;
static int queue_len;
static sem_t sem;

static void *tls_worker(void *arg) {
    long i = (long)arg;
    if (tls_value != 7) return (void *)-1L;
    tls_value = (int)i;
    snprintf(tls_buf, sizeof tls_buf, "thread %ld", i);
    errno = 100 + (int)i;
    for (int k = 0; k < 2000; k++) {
        pthread_mutex_lock(&m);
        counter++;
        pthread_mutex_unlock(&m);
        if (k % 100 == 0) sched_yield();
    }
    char want[64];
    snprintf(want, sizeof want, "thread %ld", i);
    if (tls_value != (int)i || strcmp(tls_buf, want) || errno != 100 + (int)i) return (void *)-2L;
    return (void *)(i * 3);
}

static void *consumer(void *arg) {
    (void)arg;
    int got = 0;
    while (got < 1000) {
        pthread_mutex_lock(&m);
        while (queue_len == 0) pthread_cond_wait(&cv, &m);
        queue_len--;
        got++;
        pthread_mutex_unlock(&m);
    }
    return (void *)(long)got;
}

static void *poster(void *arg) { (void)arg; sem_post(&sem); return 0; }
static void *exiter(void *arg) { (void)arg; pthread_exit((void *)77L); return 0; }

int main(void) {
    pthread_t t[16];
    for (long i = 0; i < 16; i++) CHECK(pthread_create(&t[i], 0, tls_worker, (void *)i) == 0, "create %ld", i);
    for (long i = 0; i < 16; i++) {
        void *r;
        pthread_join(t[i], &r);
        CHECK((long)r == i * 3, "thread %ld returned %ld (TLS/errno broken if negative)", i, (long)r);
    }
    CHECK(counter == 16 * 2000, "counter %ld", counter);
    CHECK(tls_value == 7, "main's TLS untouched: %d", tls_value);

    pthread_t c[3];
    for (int i = 0; i < 3; i++) pthread_create(&c[i], 0, consumer, 0);
    for (int i = 0; i < 3000; i++) {
        pthread_mutex_lock(&m);
        queue_len++;
        if (i % 3 == 0) pthread_cond_broadcast(&cv); else pthread_cond_signal(&cv);
        pthread_mutex_unlock(&m);
        if (i % 50 == 0) sched_yield();
    }
    long total = 0;
    for (int i = 0; i < 3; i++) { void *r; pthread_join(c[i], &r); total += (long)r; }
    CHECK(total == 3000, "condition variables: %ld items", total);

    sem_init(&sem, 0, 0);
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    for (int i = 0; i < 20; i++) pthread_create(&t[0], &a, poster, 0);
    for (int i = 0; i < 20; i++) sem_wait(&sem);
    void *r;
    pthread_create(&t[0], 0, exiter, 0);
    pthread_join(t[0], &r);
    CHECK((long)r == 77, "pthread_exit value %ld", (long)r);
    CHECK(syscall(SYS_gettid) == getpid(), "main thread's tid is the pid");
    printf("mt_pthread: %s (musl threads: TLS, errno, mutex, cond, sem, detach, exit)\n", fails ? "FAILED" : "ok");
    return fails ? 1 : 0;
}
