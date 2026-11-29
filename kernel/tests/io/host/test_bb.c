/* Host unit test of the pipe's bounded buffer (kernel/ipc/bounded_buffer.c), with threads
 * playing reader and writer processes. */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <kernel/file.h>
#include "bounded_buffer.h"

extern __thread int host_signal_pending;
void host_kick(void);
static int pass, fail;
#define CHECK(c, n) do { if (c) pass++; else { fail++; printf("FAIL %s (line %d)\n", n, __LINE__); } } while (0)

static int64_t bw(struct bounded_buffer *bb, const void *p, size_t n, int nb, int *broken) {
    struct io_buf b = { (char *)p, n, 0, 0 };
    return bb_write(bb, &b, nb, broken);
}
static int64_t br(struct bounded_buffer *bb, void *p, size_t n, int nb) {
    struct io_buf b = { p, n, 0, 0 };
    return bb_read(bb, &b, nb);
}

/* ---- single-threaded semantics ---- */
static void basics(void) {
    struct bounded_buffer bb;
    int broken;
    char buf[20000];
    CHECK(bb_init(&bb, 16384) == 0, "init");
    CHECK(br(&bb, buf, 10, 1) == -11, "empty nonblocking read: EAGAIN");
    CHECK(bw(&bb, "hello", 5, 0, &broken) == 5 && !broken, "write");
    CHECK(bb_count(&bb) == 5 && bb_space(&bb) == 16379, "count/space");
    CHECK(br(&bb, buf, 3, 0) == 3 && !memcmp(buf, "hel", 3), "partial read");
    CHECK(br(&bb, buf, 100, 0) == 2 && !memcmp(buf, "lo", 2), "read rest (returns what is there)");
    /* wrap-around */
    memset(buf, 'x', sizeof buf);
    CHECK(bw(&bb, buf, 16000, 1, &broken) == 16000, "fill most");
    CHECK(br(&bb, buf, 15000, 1) == 15000, "drain most");
    for (int i = 0; i < 10000; i++) buf[i] = (char)i;
    CHECK(bw(&bb, buf, 10000, 1, &broken) == 10000, "write across the wrap");
    char out[20000];
    CHECK(br(&bb, out, 1000, 1) == 1000, "skip old");
    CHECK(br(&bb, out, 20000, 1) == 10000 && !memcmp(out, buf, 10000), "wrapped data intact");
    /* atomic vs non-atomic nonblocking writes */
    CHECK(bw(&bb, buf, 16384 - 100, 1, &broken) == 16384 - 100, "fill to 100 free");
    CHECK(bw(&bb, buf, 200, 1, &broken) == -11, "atomic write that does not fit: EAGAIN");
    CHECK(bw(&bb, buf, 5000, 1, &broken) == 100, "big write takes the room left");
    CHECK(bw(&bb, buf, 1, 1, &broken) == -11, "full: EAGAIN");
    /* EFAULT */
    struct io_buf bad = { NULL, 10, 0, 1 };
    br(&bb, out, 16384, 1);
    CHECK(bb_write(&bb, &bad, 1, &broken) == -14, "bad user pointer: EFAULT");
    CHECK(bb_count(&bb) == 0, "nothing stored after EFAULT");
    /* EOF and EPIPE */
    bw(&bb, "zz", 2, 0, &broken);
    bb_close_writer(&bb);
    CHECK(br(&bb, out, 10, 0) == 2, "data before EOF");
    CHECK(br(&bb, out, 10, 0) == 0, "EOF");
    bb_destroy(&bb);
    bb_init(&bb, 4096 * 4);
    bb_close_reader(&bb);
    CHECK(bw(&bb, "x", 1, 0, &broken) == -32 && broken, "no reader: EPIPE + broken");
    bb_destroy(&bb);
}

/* ---- producer / consumer threads ---- */
static struct bounded_buffer tb;
#define TOTAL (8 << 20)
static void *producer(void *a) {
    (void)a;
    unsigned seed = 7;
    static char chunk[9000];
    long sent = 0;
    int broken;
    while (sent < TOTAL) {
        size_t n = (size_t)(rand_r(&seed) % sizeof chunk) + 1;
        if (n > (size_t)(TOTAL - sent)) n = (size_t)(TOTAL - sent);
        for (size_t i = 0; i < n; i++) chunk[i] = (char)((sent + (long)i) * 13 + 1);
        int64_t w = bw(&tb, chunk, n, 0, &broken);
        if (w <= 0) break;
        if ((size_t)w != n) { /* blocking writes complete fully */
            fprintf(stderr, "short blocking write %ld of %zu\n", (long)w, n);
            break;
        }
        sent += w;
    }
    bb_close_writer(&tb);
    return (void *)sent;
}
static void stream(void) {
    bb_init(&tb, 16384);
    pthread_t t;
    pthread_create(&t, NULL, producer, NULL);
    static char buf[7000];
    long got = 0, bad = 0;
    for (;;) {
        int64_t n = br(&tb, buf, sizeof buf, 0);
        if (n <= 0) break;
        for (int64_t i = 0; i < n; i++) if (buf[i] != (char)((got + i) * 13 + 1)) bad++;
        got += n;
    }
    void *sent;
    pthread_join(t, &sent);
    CHECK(got == TOTAL && (long)sent == TOTAL && bad == 0, "8 MiB stream between two threads");
    bb_close_reader(&tb);
    bb_destroy(&tb);
}

#define WRITERS 6
#define RECS 3000
#define RL 512
static void *rec_writer(void *a) {
    long w = (long)a;
    char rec[RL];
    int broken;
    memset(rec, 'A' + (int)w, RL);
    rec[RL - 1] = '\n';
    for (int i = 0; i < RECS; i++) if (bw(&tb, rec, RL, 0, &broken) != RL) return (void *)1;
    return NULL;
}
static void records(void) {
    bb_init(&tb, 16384);
    tb.writers = WRITERS;
    pthread_t t[WRITERS];
    for (long w = 0; w < WRITERS; w++) pthread_create(&t[w], NULL, rec_writer, (void *)w);
    long counts[WRITERS] = { 0 }, broken = 0;
    char rec[RL];
    size_t have = 0;
    for (int done = 0; !done;) {
        /* read in odd sizes to cross record boundaries */
        int64_t n = br(&tb, rec + have, RL - have < 333 ? RL - have : 333, 0);
        if (n < 0) { broken++; break; }
        if (n == 0) break;
        have += (size_t)n;
        if (have == RL) {
            int w = rec[0] - 'A', ok = w >= 0 && w < WRITERS && rec[RL - 1] == '\n';
            for (int i = 1; ok && i < RL - 1; i++) if (rec[i] != rec[0]) ok = 0;
            if (ok) counts[w]++; else broken++;
            have = 0;
        }
        if (bb_count(&tb) == 0 && tb.writers == 0) done = 0;
        int alive = 0;
        for (int w = 0; w < WRITERS; w++) if (counts[w] < RECS) alive = 1;
        if (!alive && bb_count(&tb) == 0) done = 1;
    }
    for (int w = 0; w < WRITERS; w++) pthread_join(t[w], NULL);
    int ok = broken == 0;
    for (int w = 0; w < WRITERS; w++) if (counts[w] != RECS) ok = 0;
    CHECK(ok, "6 writers x 3000 records of 512 bytes (< PIPE_BUF): never interleaved");
    bb_destroy(&tb);
}

/* A blocked reader wakes with EOF when the writer closes; a blocked writer wakes with
 * EPIPE when the reader closes; a pending signal gives EINTR. */
static void *closer_w(void *a) { (void)a; usleep(100000); bb_close_writer(&tb); return NULL; }
static void *closer_r(void *a) { (void)a; usleep(100000); bb_close_reader(&tb); return NULL; }
static void wakeups(void) {
    char c[20000];
    int broken;
    pthread_t t;
    bb_init(&tb, 16384);
    pthread_create(&t, NULL, closer_w, NULL);
    CHECK(br(&tb, c, 1, 0) == 0, "blocked reader sees EOF when the writer closes");
    pthread_join(t, NULL);
    bb_destroy(&tb);

    bb_init(&tb, 16384);
    memset(c, 1, sizeof c);
    pthread_create(&t, NULL, closer_r, NULL);
    int64_t r = bw(&tb, c, 20000, 0, &broken);
    CHECK(r == 16384 && broken, "blocked writer: partial count, then broken pipe");
    pthread_join(t, NULL);
    bb_destroy(&tb);

    bb_init(&tb, 16384);
    host_signal_pending = 1;
    CHECK(br(&tb, c, 1, 0) == -4, "signal pending: EINTR before sleeping");
    bw(&tb, c, 16384, 0, &broken);
    CHECK(bw(&tb, c, 10, 0, &broken) == -4, "full pipe + signal: EINTR");
    host_signal_pending = 0;
    bb_destroy(&tb);
}

int main(void) {
    basics();
    stream();
    records();
    wakeups();
    printf("test_bb: %d passed, %d failed\n", pass, fail);
    return fail != 0;
}
