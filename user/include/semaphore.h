/* semaphore.h - POSIX unnamed semaphores (OSTEP chapter 31), libc/semaphore.c.
 * Built on the futex system call like the pthread locks: sem_post with nobody waiting and
 * sem_wait on a positive value make no system call. pshared = 1 works for a semaphore in
 * memory shared between processes (mmap MAP_SHARED|MAP_ANONYMOUS before fork). Named
 * semaphores (sem_open) are not supported. */
#ifndef _SEMAPHORE_H
#define _SEMAPHORE_H
#include <time.h>

typedef struct {
    volatile int __value;            /* the futex word: the semaphore's value, never < 0 */
    volatile int __waiters;          /* threads asleep in sem_wait */
    int __pshared;
    int __pad;
} sem_t;

#define SEM_VALUE_MAX 0x7fffffff
#define SEM_FAILED ((sem_t *)0)

int sem_init(sem_t *s, int pshared, unsigned value);
int sem_destroy(sem_t *s);
int sem_wait(sem_t *s);
int sem_trywait(sem_t *s);
int sem_timedwait(sem_t *s, const struct timespec *abstime);
int sem_post(sem_t *s);
int sem_getvalue(sem_t *s, int *value);
#endif
