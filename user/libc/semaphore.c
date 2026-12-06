/* semaphore.c - POSIX unnamed semaphores (OSTEP chapter 31) on futexes.
 *
 * The value lives in the futex word itself and never goes below 0. sem_wait takes one if
 * the value is positive (an atomic compare-and-swap, no system call); otherwise it sleeps
 * on "the value is still 0". sem_post adds one and wakes one sleeper, if there is any
 * (the __waiters count saves the system call when nobody sleeps). */
#include <semaphore.h>
#include <errno.h>
#include <time.h>
#include <k36_trace.h>
#include "internal.h"

int sem_init(sem_t *s, int pshared, unsigned value) {
    if (value > SEM_VALUE_MAX) { errno = EINVAL; return -1; }
    s->__value = (int)value;
    s->__waiters = 0;
    s->__pshared = pshared != 0;
    s->__pad = 0;
    return 0;
}

int sem_destroy(sem_t *s) { (void)s; return 0; }

int sem_trywait(sem_t *s) {
    int v;
    while ((v = s->__value) > 0)
        if (__atomic_compare_exchange_n(&s->__value, &v, v - 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            return 0;
    errno = EAGAIN;
    return -1;
}

static int sem_wait_until(sem_t *s, const struct timespec *abs) {
    for (;;) {
        if (sem_trywait(s) == 0) return 0;
        struct timespec rel, now;
        if (abs) {
            if (abs->tv_nsec < 0 || abs->tv_nsec >= 1000000000L) { errno = EINVAL; return -1; }
            clock_gettime(CLOCK_REALTIME, &now);
            rel.tv_sec = abs->tv_sec - now.tv_sec;
            rel.tv_nsec = abs->tv_nsec - now.tv_nsec;
            if (rel.tv_nsec < 0) { rel.tv_nsec += 1000000000L; rel.tv_sec--; }
            if (rel.tv_sec < 0) { errno = ETIMEDOUT; return -1; }
        }
        __atomic_add_fetch(&s->__waiters, 1, __ATOMIC_SEQ_CST);
        long r = __futex_wait(&s->__value, 0, abs ? &rel : 0, K36_FUTEX_HINT_SEM, !s->__pshared);
        __atomic_sub_fetch(&s->__waiters, 1, __ATOMIC_SEQ_CST);
        if (r == -EINTR) { errno = EINTR; return -1; }   /* POSIX: a signal interrupts sem_wait */
        if (r == -ETIMEDOUT) { errno = ETIMEDOUT; return -1; }
    }
}

int sem_wait(sem_t *s) { return sem_wait_until(s, 0); }
int sem_timedwait(sem_t *s, const struct timespec *abs) { return sem_wait_until(s, abs); }

int sem_post(sem_t *s) {
    int v = s->__value;
    do {
        if (v == SEM_VALUE_MAX) { errno = EOVERFLOW; return -1; }
    } while (!__atomic_compare_exchange_n(&s->__value, &v, v + 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
    if (s->__waiters) __futex_wake(&s->__value, 1, K36_FUTEX_HINT_SEM, !s->__pshared);
    return 0;
}

int sem_getvalue(sem_t *s, int *value) {
    *value = s->__value;
    return 0;
}
