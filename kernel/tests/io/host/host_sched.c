/* Host stand-ins for the kernel services the bounded buffer uses: kmalloc, io_buf copies,
 * and the sched.h mutex/condvar, emulated with one pthread mutex ("the CPU") and a
 * generation counter per condition variable. A thread-local flag simulates a pending
 * signal so the -EINTR paths can be tested. */
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <kernel/file.h>
#include <kernel/sched.h>

void *kmalloc(size_t n) { return malloc(n); }
void *kzalloc(size_t n) { return calloc(1, n); }
void kfree(void *p) { free(p); }

/* user == 1 and base == NULL simulate an invalid user pointer */
int iobuf_put(struct io_buf *b, const void *src, size_t n) {
    if (n > b->len - b->done) n = b->len - b->done;
    if (b->user && !b->base) return -14;
    memcpy(b->base + b->done, src, n);
    b->done += n;
    return 0;
}
int iobuf_get(struct io_buf *b, void *dst, size_t n) {
    if (n > b->len - b->done) n = b->len - b->done;
    if (b->user && !b->base) return -14;
    memcpy(dst, b->base + b->done, n);
    b->done += n;
    return 0;
}

static pthread_mutex_t G = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t Gcv = PTHREAD_COND_INITIALIZER;
__thread int host_signal_pending;

void mutex_lock(struct mutex *m) {
    pthread_mutex_lock(&G);
    while (m->locked) pthread_cond_wait(&Gcv, &G);
    m->locked = 1;
    pthread_mutex_unlock(&G);
}
void mutex_unlock(struct mutex *m) {
    pthread_mutex_lock(&G);
    m->locked = 0;
    pthread_cond_broadcast(&Gcv);
    pthread_mutex_unlock(&G);
}
int mutex_trylock(struct mutex *m) {
    pthread_mutex_lock(&G);
    int ok = !m->locked;
    if (ok) m->locked = 1;
    pthread_mutex_unlock(&G);
    return ok;
}
#define GEN(cv) (*(uintptr_t *)&(cv)->wq.head)
static int wait_common(struct condvar *cv, struct mutex *m, int intr) {
    pthread_mutex_lock(&G);
    if (intr && host_signal_pending) { pthread_mutex_unlock(&G); return -4; }
    uintptr_t gen = GEN(cv);
    m->locked = 0;                 /* release the mutex and sleep: one atomic step under G */
    pthread_cond_broadcast(&Gcv);
    while (GEN(cv) == gen && !(intr && host_signal_pending)) pthread_cond_wait(&Gcv, &G);
    while (m->locked) pthread_cond_wait(&Gcv, &G);
    m->locked = 1;
    int r = intr && host_signal_pending ? -4 : 0;
    pthread_mutex_unlock(&G);
    return r;
}
void cv_wait(struct condvar *cv, struct mutex *m) { wait_common(cv, m, 0); }
int cv_wait_intr(struct condvar *cv, struct mutex *m) { return wait_common(cv, m, 1); }
void cv_signal(struct condvar *cv) { cv_broadcast(cv); }  /* spurious wake-ups are allowed */
void cv_broadcast(struct condvar *cv) {
    pthread_mutex_lock(&G);
    GEN(cv)++;
    pthread_cond_broadcast(&Gcv);
    pthread_mutex_unlock(&G);
}
void host_kick(void) {        /* wake everybody (after setting a signal flag) */
    pthread_mutex_lock(&G);
    pthread_cond_broadcast(&Gcv);
    pthread_mutex_unlock(&G);
}
