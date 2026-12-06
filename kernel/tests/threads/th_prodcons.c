/* th_prodcons: the bounded buffer of OSTEP Figure 30.12: a mutex and two condition
 * variables (empty, fill), with while loops. P producers and C consumers move N items
 * through a 10-slot buffer; every item arrives exactly once (sum and count). */
#include "thlib.h"

#define MAX 10
static int buffer[MAX];
static int fill_ptr, use_ptr, count;
static pthread_cond_t empty = PTHREAD_COND_INITIALIZER, fill = PTHREAD_COND_INITIALIZER;
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static long loops;
static long long sum_got;
static long n_got;

static void put(int v) { buffer[fill_ptr] = v; fill_ptr = (fill_ptr + 1) % MAX; count++; }
static int get(void) { int v = buffer[use_ptr]; use_ptr = (use_ptr + 1) % MAX; count--; return v; }

static void *producer(void *arg) {
    int base = (int)(long)arg;
    for (long i = 0; i < loops; i++) {
        pthread_mutex_lock(&mutex);
        while (count == MAX) pthread_cond_wait(&empty, &mutex);
        put(base + (int)i);
        pthread_cond_signal(&fill);
        pthread_mutex_unlock(&mutex);
    }
    return 0;
}

static void *consumer(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&mutex);
        while (count == 0) pthread_cond_wait(&fill, &mutex);
        int v = get();
        if (v >= 0) { sum_got += v; n_got++; }
        pthread_cond_signal(&empty);
        pthread_mutex_unlock(&mutex);
        if (v < 0) return 0;            /* end marker */
    }
}

int main(int argc, char **argv) {
    loops = argc > 1 ? atol(argv[1]) : 50000;
    int P = 2, C = 3;
    pthread_t p[2], c[3];
    long t0 = now_ms();
    for (int i = 0; i < C; i++) pthread_create(&c[i], 0, consumer, 0);
    for (int i = 0; i < P; i++) pthread_create(&p[i], 0, producer, (void *)(long)(i * 1000000));
    for (int i = 0; i < P; i++) pthread_join(p[i], 0);
    for (int i = 0; i < C; i++) {               /* one end marker per consumer */
        pthread_mutex_lock(&mutex);
        while (count == MAX) pthread_cond_wait(&empty, &mutex);
        put(-1);
        pthread_cond_signal(&fill);
        pthread_mutex_unlock(&mutex);
    }
    for (int i = 0; i < C; i++) pthread_join(c[i], 0);
    long long want = 0;
    for (int i = 0; i < P; i++) want += (long long)i * 1000000 * loops + (long long)loops * (loops - 1) / 2;
    NOTE("%d producers, %d consumers, %ld items each: %ld received in %ld ms", P, C, loops, n_got, now_ms() - t0);
    CHECK(n_got == P * loops, "items %ld", n_got);
    CHECK(sum_got == want, "sum %lld (%lld expected)", sum_got, want);
    CHECK(count == 0, "buffer empty at the end");
    return th_done("th_prodcons");
}
