/* pthread.h - POSIX threads for kern36 (libc/pthread.c, libc/clone.S).
 *
 * Threads are created with the kernel's clone(CLONE_THREAD) and are scheduled by the
 * kernel like processes (one CPU: they take turns, time-sliced by the scheduling policy).
 * Locks, condition variables and semaphores are built on the futex system call: taking a
 * free mutex or posting a semaphore nobody waits for is one atomic instruction, with no
 * system call; only a thread that has to wait, or has to wake somebody, enters the
 * kernel. lockwatch(1) shows exactly those moments. See pthreads(7) and docs/userland.md.
 *
 * Not supported: cancellation (pthread_cancel, cancellation points), robust,
 * priority-inheritance and process-shared mutexes (process-shared semaphores work),
 * read-write locks, spin locks, barriers, scheduling attributes, pthread_atfork,
 * pthread_attr_setstack. */
#ifndef _PTHREAD_H
#define _PTHREAD_H
#include <stddef.h>
#include <sys/types.h>
#include <time.h>
#include <signal.h>

typedef struct __pthread *pthread_t;

typedef struct {
    size_t __stacksize;              /* 0: the default (PTHREAD_STACK_DEFAULT) */
    int __detached;
    int __pad;
} pthread_attr_t;

/* A mutex: __lock is the futex word (0 free, 1 locked, 2 locked and somebody waits). */
typedef struct {
    volatile int __lock;
    int __type;                      /* PTHREAD_MUTEX_* */
    struct __pthread *volatile __owner; /* the owner (recursive and errorcheck mutexes) */
    int __count;                     /* recursive: how many times the owner holds it */
    int __pad;
} pthread_mutex_t;
typedef struct { int __type; int __pshared; } pthread_mutexattr_t;

/* A condition variable: __seq is the futex word, incremented by every signal/broadcast. */
typedef struct {
    volatile unsigned __seq;
    volatile unsigned __waiters;     /* threads asleep in pthread_cond_wait (+ destroy flag) */
    int __clock;                     /* CLOCK_REALTIME (default) or CLOCK_MONOTONIC */
    int __pad;
} pthread_cond_t;
typedef struct { int __clock; int __pshared; } pthread_condattr_t;

typedef volatile int pthread_once_t;
typedef unsigned pthread_key_t;

#define PTHREAD_MUTEX_INITIALIZER { 0, 0, 0, 0, 0 }
#define PTHREAD_COND_INITIALIZER { 0, 0, 0, 0 }
#define PTHREAD_ONCE_INIT 0

#define PTHREAD_MUTEX_NORMAL 0
#define PTHREAD_MUTEX_DEFAULT 0
#define PTHREAD_MUTEX_RECURSIVE 1
#define PTHREAD_MUTEX_ERRORCHECK 2
#define PTHREAD_CREATE_JOINABLE 0
#define PTHREAD_CREATE_DETACHED 1
#define PTHREAD_PROCESS_PRIVATE 0
#define PTHREAD_PROCESS_SHARED 1
#define PTHREAD_KEYS_MAX 64
#define PTHREAD_DESTRUCTOR_ITERATIONS 4
#define PTHREAD_STACK_MIN 16384
#define PTHREAD_STACK_DEFAULT (256 * 1024)

int pthread_create(pthread_t *thread, const pthread_attr_t *attr, void *(*start)(void *), void *arg);
int pthread_join(pthread_t thread, void **result);
int pthread_detach(pthread_t thread);
_Noreturn void pthread_exit(void *result);
pthread_t pthread_self(void);
int pthread_equal(pthread_t a, pthread_t b);
int pthread_kill(pthread_t thread, int sig);
int pthread_sigmask(int how, const sigset_t *set, sigset_t *old);
pid_t pthread_gettid_np(pthread_t thread);     /* kern36/Linux: the kernel's thread id */

int pthread_attr_init(pthread_attr_t *a);
int pthread_attr_destroy(pthread_attr_t *a);
int pthread_attr_setdetachstate(pthread_attr_t *a, int state);
int pthread_attr_getdetachstate(const pthread_attr_t *a, int *state);
int pthread_attr_setstacksize(pthread_attr_t *a, size_t size);
int pthread_attr_getstacksize(const pthread_attr_t *a, size_t *size);

int pthread_mutex_init(pthread_mutex_t *m, const pthread_mutexattr_t *attr);
int pthread_mutex_destroy(pthread_mutex_t *m);
int pthread_mutex_lock(pthread_mutex_t *m);
int pthread_mutex_trylock(pthread_mutex_t *m);
int pthread_mutex_timedlock(pthread_mutex_t *m, const struct timespec *abstime);
int pthread_mutex_unlock(pthread_mutex_t *m);
int pthread_mutexattr_init(pthread_mutexattr_t *a);
int pthread_mutexattr_destroy(pthread_mutexattr_t *a);
int pthread_mutexattr_settype(pthread_mutexattr_t *a, int type);
int pthread_mutexattr_gettype(const pthread_mutexattr_t *a, int *type);

int pthread_cond_init(pthread_cond_t *c, const pthread_condattr_t *attr);
int pthread_cond_destroy(pthread_cond_t *c);
int pthread_cond_wait(pthread_cond_t *c, pthread_mutex_t *m);
int pthread_cond_timedwait(pthread_cond_t *c, pthread_mutex_t *m, const struct timespec *abstime);
int pthread_cond_signal(pthread_cond_t *c);
int pthread_cond_broadcast(pthread_cond_t *c);
int pthread_condattr_init(pthread_condattr_t *a);
int pthread_condattr_destroy(pthread_condattr_t *a);
int pthread_condattr_setclock(pthread_condattr_t *a, clockid_t clock);
int pthread_condattr_getclock(const pthread_condattr_t *a, clockid_t *clock);

int pthread_once(pthread_once_t *once, void (*fn)(void));

int pthread_key_create(pthread_key_t *key, void (*destructor)(void *));
int pthread_key_delete(pthread_key_t key);
void *pthread_getspecific(pthread_key_t key);
int pthread_setspecific(pthread_key_t key, const void *value);
#endif
