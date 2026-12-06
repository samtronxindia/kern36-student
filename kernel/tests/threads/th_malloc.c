/* th_malloc: malloc, realloc and free called from 4 threads at once, each checking its
 * own blocks' contents. Run with MALLOC_CHECK=1 (the runner sets it), so every call also
 * verifies the whole heap (malloc_check). Without the allocator's lock the free list
 * would be corrupted within a few hundred calls. */
#include "thlib.h"

int malloc_check(void);
#define NT 4
#define LIVE 32

static void *hammer(void *arg) {
    unsigned seed = (unsigned)(long)arg * 2654435761u + 1;
    unsigned char *blk[LIVE] = { 0 };
    size_t len[LIVE] = { 0 };
    long ops = (long)arg >> 8, bad = 0;
    for (long i = 0; i < ops; i++) {
        seed = seed * 1103515245u + 12345u;
        int k = (seed >> 8) % LIVE;
        unsigned char tag = (unsigned char)(((long)arg & 0xff) ^ k);
        if (blk[k]) {
            for (size_t j = 0; j < len[k]; j++) if (blk[k][j] != tag) { bad++; break; }
            if (seed & 0x10000) { free(blk[k]); blk[k] = 0; continue; }
            size_t n = 1 + (seed >> 17) % 700;
            unsigned char *q = realloc(blk[k], n);
            if (!q) { bad++; continue; }
            for (size_t j = len[k]; j < n; j++) q[j] = tag;
            blk[k] = q;
            len[k] = n;
        } else {
            size_t n = 1 + (seed >> 17) % 2000;
            blk[k] = malloc(n);
            if (!blk[k]) { bad++; continue; }
            memset(blk[k], tag, n);
            len[k] = n;
        }
        if (i % 50 == 0) sched_yield();
    }
    for (int k = 0; k < LIVE; k++) free(blk[k]);
    return (void *)bad;
}

int main(int argc, char **argv) {
    long ops = argc > 1 ? atol(argv[1]) : 20000;
    const char *mc = getenv("MALLOC_CHECK");
    NOTE("MALLOC_CHECK=%s, %d threads x %ld operations", mc ? mc : "(unset)", NT, ops);
    pthread_t t[NT];
    long t0 = now_ms();
    for (int i = 0; i < NT; i++) pthread_create(&t[i], 0, hammer, (void *)((ops << 8) | (i + 1)));
    long bad = 0;
    for (int i = 0; i < NT; i++) { void *r; pthread_join(t[i], &r); bad += (long)r; }
    NOTE("done in %ld ms", now_ms() - t0);
    CHECK(bad == 0, "%ld corrupted or failed blocks", bad);
    CHECK(malloc_check() == 0, "heap consistent at the end");
    return th_done("th_malloc");
}
