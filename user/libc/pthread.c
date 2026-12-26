/* pthread.c - POSIX threads on kern36 (OSTEP chapters 26-30).
 *
 * THREADS. pthread_create maps a stack with mmap (a PROT_NONE guard page at the bottom, the
 * thread control block struct __pthread at the top) and calls clone (libc/clone.S) with
 *   CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM |
 *   CLONE_SETTLS | CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID
 * (the set musl and glibc pass): the kernel makes a new thread of this process that shares
 * its memory, descriptors and signal handlers, with FS base = the control block (so each
 * thread finds its own errno and thread-specific data at %fs:0), writes the thread's id
 * into t->tid before it runs, and when the thread ends writes 0 there and wakes a futex
 * waiter: that is what pthread_join sleeps on. The new thread starts in __pthread_start on
 * its own stack and calls the start function.
 *
 * LOCKS. Every lock is one 32-bit word changed with atomic instructions; the futex
 * system call is used only to sleep when the lock is taken and to wake a sleeper on
 * unlock. An uncontended lock/unlock pair is two atomic instructions and no system call.
 * mutex word: 0 free, 1 locked, 2 locked and somebody may be asleep (Drepper, "Futexes
 * Are Tricky", mutex 2): the unlock wakes only when it sees 2. Condition variables count
 * signals in a sequence word; a waiter sleeps on "the sequence is still what I saw before
 * unlocking the mutex", so a signal between the unlock and the sleep is never lost.
 *
 * ONE THREAD. A program that never calls pthread_create pays nothing: FS base stays 0,
 * errno is one static int, __libc_threaded is 0 and malloc and stdio take no locks. The
 * first pthread_create sets FS base for the main thread to a static control block. The
 * few pieces every program needs (errno, the library's lock, the futex calls) are in
 * libc/threadlib.c, so that a program without threads does not link this file at all:
 * its memory layout, and so what pagewatch and mallocwatch show, stay as before.
 *
 * Every futex call passes K36_FUTEX_HINT(kind) as its last argument; Linux ignores it, and
 * kern36 records it so that lockwatch(1) can say "mutex" or "condition variable". */
#include <pthread.h>
#include <semaphore.h>
#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <k36_trace.h>
#include "internal.h"

#define FUTEX_WAIT 0
#define FUTEX_WAKE 1
#define FUTEX_PRIVATE 128
#define CLONE_FLAGS (0x100 | 0x200 | 0x400 | 0x800 | 0x10000 | 0x40000 | 0x80000 | 0x100000 | 0x200000)
#define ARCH_SET_FS 0x1002

static struct __pthread main_thread;
/* Threads of this process that have not yet called pthread_exit (main included). The one
 * that brings it to 0 is the last: it ends the process as if by exit(0) (POSIX), so stdio
 * buffers are flushed and atexit functions run. Without this, a program whose main thread
 * ends with pthread_exit lost all output still buffered (stdout to a pipe or file). */
static volatile int live_threads = 1;
#define cas __libc_cas
#define xchg __libc_xchg

/* An absolute time on `clock` as a relative timespec for FUTEX_WAIT; 0 if it has passed. */
static int rel_from_abs(const struct timespec *abs, int clock, struct timespec *rel) {
    struct timespec now;
    if (abs->tv_nsec < 0 || abs->tv_nsec >= 1000000000L) return EINVAL;
    clock_gettime(clock, &now);
    rel->tv_sec = abs->tv_sec - now.tv_sec;
    rel->tv_nsec = abs->tv_nsec - now.tv_nsec;
    if (rel->tv_nsec < 0) { rel->tv_nsec += 1000000000L; rel->tv_sec--; }
    if (rel->tv_sec < 0) return ETIMEDOUT;
    return 0;
}

/* ---- the thread list ------------------------------------------------------------------- */

/* THE THREAD LIST. A pthread_t points into the thread's own mapping, which goes away when
 * the thread is joined (or, detached, ends). So that a second pthread_join or a late
 * pthread_detach is ESRCH and not a SIGSEGV, both first look the handle up here, comparing
 * addresses only: a thread on the list has its control block mapped. A thread is on the
 * list from pthread_create until somebody takes over freeing it: pthread_join (which takes
 * it off before it waits, so only one caller can ever unmap it) or, detached, the thread
 * itself. The main thread is never on it. A handle whose address a later thread got again
 * is not detected (POSIX: using it is undefined).
 *
 * list_lock is held only for the few instructions that search or change the list; nothing
 * is called or waited for with it held, so it has no place in the lock order (stdio.c).
 * Each change is one store to a link, so the list is whole at every moment: fork does not
 * need the lock, the child only starts with a fresh one. */
static struct __pthread *thread_list;
static struct __libc_lock list_lock;

static void list_add(struct __pthread *t) {
    __libc_lock(&list_lock);
    t->next = thread_list;
    __atomic_store_n(&thread_list, t, __ATOMIC_SEQ_CST);
    __libc_unlock(&list_lock);
}

/* The link that points at t, or NULL if t is not on the list. list_lock held. */
static struct __pthread **list_find(struct __pthread *t) {
    for (struct __pthread **pp = &thread_list; *pp; pp = &(*pp)->next)
        if (*pp == t) return pp;
    return 0;
}

static void list_remove(struct __pthread *t) {
    __libc_lock(&list_lock);
    struct __pthread **pp = list_find(t);
    if (pp) __atomic_store_n(pp, t->next, __ATOMIC_SEQ_CST);
    __libc_unlock(&list_lock);
}

/* ---- the first thread ------------------------------------------------------------------ */

static pid_t __fork_threaded(void);

/* Before the first pthread_create: give the main thread a control block, move errno into
 * it, and set FS base. From then on errno and pthread_self go through %fs:0. */
static int threads_init(void) {
    if (__libc_threaded) return 0;
    struct __pthread *m = &main_thread;
    m->self = m;
    m->tid = (int)__sc0(SYS_gettid);
    m->detach_state = DT_JOINABLE;
    m->errno_val = *__errno_location();
    long r = __sc2(SYS_arch_prctl, ARCH_SET_FS, (long)m);
    if (r < 0) return (int)-r;
    __libc_fork_hook = __fork_threaded;
    __libc_threaded = 1;
    return 0;
}

pthread_t pthread_self(void) {
    if (!__libc_threaded) {
        main_thread.self = &main_thread;
        return &main_thread;
    }
    return __pthread_self();
}

int pthread_equal(pthread_t a, pthread_t b) { return a == b; }

pid_t pthread_gettid_np(pthread_t t) {
    if (t == &main_thread && !__libc_threaded) return (pid_t)__sc0(SYS_gettid);
    return t->tid;
}

/* fork() in a threaded program: only the calling thread goes on in the child (POSIX). Hold
 * malloc's and stdio's locks across the fork so that the child does not inherit them in
 * the middle of an update by another thread; then release them on both sides. */
void __stdio_fork(int phase);       /* libc/stdio.c */
static pid_t __fork_threaded(void) {
    __stdio_fork(0);
    __libc_lock(&__malloc_lock);
    long r = __sc0(SYS_fork);
    if (r == 0) {
        struct __pthread *self = __pthread_self();
        self->tid = (int)__sc0(SYS_gettid);
        live_threads = 1;                           /* only this thread goes on */
        struct __libc_lock fresh = { 0, 0, 0 };
        __malloc_lock = fresh;
        list_lock = fresh;                          /* thread_list itself is whole: see above */
        __stdio_fork(2);
        return 0;
    }
    __libc_unlock(&__malloc_lock);
    __stdio_fork(1);
    return (pid_t)__sys_ret(r);
}

/* ---- create, exit, join, detach ---------------------------------------------------------- */

int __clone(int (*fn)(void *), void *stack, int flags, void *arg, volatile int *ptid,
            void *tls, volatile int *ctid);
_Noreturn void __unmapself(void *base, size_t size);

static void (*key_dtor[PTHREAD_KEYS_MAX])(void *);
static volatile int key_used[PTHREAD_KEYS_MAX];

static void run_tsd_destructors(struct __pthread *self) {
    for (int round = 0; round < PTHREAD_DESTRUCTOR_ITERATIONS; round++) {
        int again = 0;
        for (int k = 0; k < PTHREAD_KEYS_MAX; k++) {
            void *v = self->tsd[k];
            if (!v || !key_used[k] || !key_dtor[k]) continue;
            self->tsd[k] = 0;
            key_dtor[k](v);
            again = 1;
        }
        if (!again) break;
    }
}

_Noreturn void pthread_exit(void *result) {
    struct __pthread *self = (struct __pthread *)pthread_self();
    self->result = result;
    run_tsd_destructors(self);
    if (__atomic_sub_fetch(&live_threads, 1, __ATOMIC_SEQ_CST) == 0) exit(0);
    if (self == &main_thread) {
        /* The main thread's stack is the process's: it just ends. The process goes on
         * until its last thread ends. */
        for (;;) __sc1(SYS_exit, 0);
    }
    if (cas(&self->detach_state, DT_JOINABLE, DT_EXITING) == DT_DETACHED) {
        /* Nobody will join: free our own stack. No signal may run on it after the
         * munmap, and the kernel must not write the tid word into freed memory. */
        unsigned long all = ~0UL;
        __sc4(SYS_rt_sigprocmask, SIG_BLOCK, &all, 0, 8);
        list_remove(self);
        __sc1(SYS_set_tid_address, 0);
        __unmapself(self->map, self->map_size);
    }
    for (;;) __sc1(SYS_exit, 0);    /* the kernel clears self->tid and wakes the joiner */
}

/* The new thread's first function, on its own stack (called from __clone). */
static int __pthread_start(void *arg) {
    struct __pthread *self = arg;
    pthread_exit(self->start(self->arg));
}

int pthread_create(pthread_t *res, const pthread_attr_t *attr, void *(*start)(void *), void *arg) {
    int r = threads_init();
    if (r) return r;
    size_t page = __page_size, stack = attr && attr->__stacksize ? attr->__stacksize : PTHREAD_STACK_DEFAULT;
    size_t size = (page + stack + sizeof(struct __pthread) + page - 1) & ~(page - 1);
    char *map = mmap(0, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (map == MAP_FAILED) return EAGAIN;
    mprotect(map, page, PROT_NONE);                       /* guard page: overflow -> SIGSEGV */
    struct __pthread *t = (struct __pthread *)((uintptr_t)(map + size - sizeof *t) & ~(uintptr_t)63);
    memset(t, 0, sizeof *t);
    t->self = t;
    t->map = map;
    t->map_size = size;
    t->start = start;
    t->arg = arg;
    t->detach_state = attr && attr->__detached ? DT_DETACHED : DT_JOINABLE;
    void *sp = (void *)((uintptr_t)t & ~(uintptr_t)15);
    __atomic_add_fetch(&live_threads, 1, __ATOMIC_SEQ_CST);
    list_add(t);                     /* before it runs: it may detach itself and end */
    long tid = __clone(__pthread_start, sp, CLONE_FLAGS, t, &t->tid, t, &t->tid);
    if (tid < 0) {
        __atomic_sub_fetch(&live_threads, 1, __ATOMIC_SEQ_CST);
        list_remove(t);
        munmap(map, size);
        return tid == -ENOMEM ? EAGAIN : (int)-tid;
    }
    *res = t;
    return 0;
}

/* Wait for t to end and free it. The caller has taken t off the list: t is its own. */
static void reap(struct __pthread *t, void **result) {
    int tid;
    while ((tid = t->tid) != 0) {
        long r = __futex_wait(&t->tid, tid, 0, K36_FUTEX_HINT_JOIN, 0);
        (void)r;                     /* woken, EAGAIN (it changed), EINTR: look again */
    }
    if (result) *result = t->result;
    munmap(t->map, t->map_size);     /* the stack and the control block */
}

int pthread_join(pthread_t t, void **result) {
    if (!t || t == pthread_self()) return t ? EDEADLK : ESRCH;
    if (t == &main_thread) return EINVAL;
    __libc_lock(&list_lock);
    struct __pthread **pp = list_find(t);
    int e = !pp ? ESRCH : t->detach_state == DT_DETACHED ? EINVAL : 0;
    if (!e) __atomic_store_n(pp, t->next, __ATOMIC_SEQ_CST);
    __libc_unlock(&list_lock);
    if (e) return e;                 /* ESRCH: joined already, or detached and gone */
    reap(t, result);
    return 0;
}

int pthread_detach(pthread_t t) {
    if (!t) return ESRCH;
    if (t == &main_thread)
        return cas(&t->detach_state, DT_JOINABLE, DT_DETACHED) == DT_DETACHED ? EINVAL : 0;
    __libc_lock(&list_lock);
    struct __pthread **pp = list_find(t);
    int old = pp ? cas(&t->detach_state, DT_JOINABLE, DT_DETACHED) : -1;
    if (old == DT_EXITING) __atomic_store_n(pp, t->next, __ATOMIC_SEQ_CST);
    __libc_unlock(&list_lock);
    if (old == DT_EXITING) reap(t, 0);                    /* already ending: clean up now */
    return !pp ? ESRCH : old == DT_DETACHED ? EINVAL : 0;
}

int pthread_kill(pthread_t t, int sig) {
    long r = __sc3(SYS_tgkill, __sc0(SYS_getpid), pthread_gettid_np(t), sig);
    return r < 0 ? (int)-r : 0;
}

int pthread_sigmask(int how, const sigset_t *set, sigset_t *old) {
    long r = __sc4(SYS_rt_sigprocmask, how, set, old, 8);
    return r < 0 ? (int)-r : 0;
}

/* ---- attributes ---------------------------------------------------------------------------- */

int pthread_attr_init(pthread_attr_t *a) { memset(a, 0, sizeof *a); return 0; }
int pthread_attr_destroy(pthread_attr_t *a) { (void)a; return 0; }
int pthread_attr_setdetachstate(pthread_attr_t *a, int s) {
    if (s != PTHREAD_CREATE_JOINABLE && s != PTHREAD_CREATE_DETACHED) return EINVAL;
    a->__detached = s;
    return 0;
}
int pthread_attr_getdetachstate(const pthread_attr_t *a, int *s) { *s = a->__detached; return 0; }
int pthread_attr_setstacksize(pthread_attr_t *a, size_t size) {
    if (size < PTHREAD_STACK_MIN) return EINVAL;
    a->__stacksize = size;
    return 0;
}
int pthread_attr_getstacksize(const pthread_attr_t *a, size_t *size) {
    *size = a->__stacksize ? a->__stacksize : PTHREAD_STACK_DEFAULT;
    return 0;
}

/* ---- mutexes ----------------------------------------------------------------------------------- */

int pthread_mutexattr_init(pthread_mutexattr_t *a) { memset(a, 0, sizeof *a); return 0; }
int pthread_mutexattr_destroy(pthread_mutexattr_t *a) { (void)a; return 0; }
int pthread_mutexattr_settype(pthread_mutexattr_t *a, int type) {
    if (type < PTHREAD_MUTEX_NORMAL || type > PTHREAD_MUTEX_ERRORCHECK) return EINVAL;
    a->__type = type;
    return 0;
}
int pthread_mutexattr_gettype(const pthread_mutexattr_t *a, int *type) { *type = a->__type; return 0; }

int pthread_mutex_init(pthread_mutex_t *m, const pthread_mutexattr_t *a) {
    memset((void *)m, 0, sizeof *m);
    if (a) m->__type = a->__type;
    return 0;
}

int pthread_mutex_destroy(pthread_mutex_t *m) { return m->__lock ? EBUSY : 0; }

/* The owner of a recursive or errorcheck mutex: the thread's control block (the main
 * thread's is the same before and after the first pthread_create; no system call). */
static struct __pthread *me(void) { return pthread_self(); }

/* Wait for the word to be free and take it as 2 ("maybe somebody waits"). abs: deadline
 * (CLOCK_REALTIME) or NULL. 0 or ETIMEDOUT. */
static int lock_slow(volatile int *w, int c, const struct timespec *abs) {
    if (c != 2) c = xchg(w, 2);
    while (c) {
        struct timespec rel;
        if (abs) {
            int e = rel_from_abs(abs, CLOCK_REALTIME, &rel);
            if (e) return e;
        }
        __futex_wait(w, 2, abs ? &rel : 0, K36_FUTEX_HINT_MUTEX, 1);
        c = xchg(w, 2);
    }
    return 0;
}

static int mutex_lock(pthread_mutex_t *m, const struct timespec *abs) {
    if (m->__type != PTHREAD_MUTEX_NORMAL) {
        struct __pthread *self = me();
        if (m->__owner == self) {
            if (m->__type == PTHREAD_MUTEX_ERRORCHECK) return EDEADLK;
            m->__count++;
            return 0;
        }
        int c = cas(&m->__lock, 0, 1);
        if (c && (c = lock_slow(&m->__lock, c, abs))) return c;
        m->__owner = self;
        m->__count = 1;
        return 0;
    }
    int c = cas(&m->__lock, 0, 1);              /* the fast path: free -> locked */
    if (c == 0) return 0;
    return lock_slow(&m->__lock, c, abs);
}

int pthread_mutex_lock(pthread_mutex_t *m) { return mutex_lock(m, 0); }
int pthread_mutex_timedlock(pthread_mutex_t *m, const struct timespec *abs) { return mutex_lock(m, abs); }

int pthread_mutex_trylock(pthread_mutex_t *m) {
    if (m->__type != PTHREAD_MUTEX_NORMAL) {
        struct __pthread *self = me();
        if (m->__owner == self && m->__type == PTHREAD_MUTEX_RECURSIVE) { m->__count++; return 0; }
        if (cas(&m->__lock, 0, 1)) return EBUSY;
        m->__owner = self;
        m->__count = 1;
        return 0;
    }
    return cas(&m->__lock, 0, 1) ? EBUSY : 0;
}

int pthread_mutex_unlock(pthread_mutex_t *m) {
    if (m->__type != PTHREAD_MUTEX_NORMAL) {
        if (m->__owner != me()) return EPERM;
        if (--m->__count > 0) return 0;
        m->__owner = NULL;
    }
    if (xchg(&m->__lock, 0) == 2)               /* somebody may sleep on it: wake one */
        __futex_wake(&m->__lock, 1, K36_FUTEX_HINT_MUTEX, 1);
    return 0;
}

/* ---- condition variables --------------------------------------------------------------------- */

int pthread_condattr_init(pthread_condattr_t *a) { memset(a, 0, sizeof *a); return 0; }
int pthread_condattr_destroy(pthread_condattr_t *a) { (void)a; return 0; }
int pthread_condattr_setclock(pthread_condattr_t *a, clockid_t clock) {
    if (clock != CLOCK_REALTIME && clock != CLOCK_MONOTONIC) return EINVAL;
    a->__clock = clock;
    return 0;
}
int pthread_condattr_getclock(const pthread_condattr_t *a, clockid_t *clock) { *clock = a->__clock; return 0; }

int pthread_cond_init(pthread_cond_t *c, const pthread_condattr_t *a) {
    memset((void *)c, 0, sizeof *c);
    if (a) c->__clock = a->__clock;
    return 0;
}

/* POSIX lets a program destroy (and free) a condition variable as soon as no thread is
 * BLOCKED on it, e.g. right after a broadcast, while the woken threads have not run yet.
 * So a waiter stops touching the condition variable as soon as it wakes (before it takes
 * the mutex back), and destroy waits for the woken ones to get that far: it sets
 * COND_DESTROYING in __waiters, and the waiter whose decrement leaves only that bit wakes
 * it (one atomic word, so the flag and the count cannot pass each other). As on glibc,
 * destroying a condition variable that threads are still blocked on (undefined) waits. */
#define COND_DESTROYING 0x80000000u
int pthread_cond_destroy(pthread_cond_t *c) {
    unsigned v = __atomic_or_fetch(&c->__waiters, COND_DESTROYING, __ATOMIC_SEQ_CST);
    while (v != COND_DESTROYING) {
        __futex_wait((volatile int *)&c->__waiters, (int)v, 0, K36_FUTEX_HINT_COND, 1);
        v = c->__waiters;
    }
    return 0;
}
static void cond_leave(pthread_cond_t *c) {
    /* the last access to *c by this waiter (the wake only uses the address) */
    if (__atomic_sub_fetch(&c->__waiters, 1, __ATOMIC_SEQ_CST) == COND_DESTROYING)
        __futex_wake((volatile int *)&c->__waiters, 1, K36_FUTEX_HINT_COND, 1);
}

/* Mesa semantics (OSTEP 30.1): being woken means only "the condition may have changed";
 * the caller re-checks it in a while loop. Spurious wake-ups are possible (a signal, or a
 * signal that raced with the sleep), which is allowed by POSIX. */
static int cond_wait(pthread_cond_t *c, pthread_mutex_t *m, const struct timespec *abs) {
    struct timespec rel;
    int e = 0;
    unsigned seq = c->__seq;
    __atomic_add_fetch(&c->__waiters, 1, __ATOMIC_SEQ_CST);
    if (abs) e = rel_from_abs(abs, c->__clock, &rel);
    if (e == 0) {
        pthread_mutex_unlock(m);
        long r = __futex_wait((volatile int *)&c->__seq, (int)seq, abs ? &rel : 0,
                              K36_FUTEX_HINT_COND, 1);
        if (r == -ETIMEDOUT) e = ETIMEDOUT;
        cond_leave(c);
        /* Take the mutex back as "maybe contended" (2) for a normal mutex, so that its
         * unlock wakes the next thread a broadcast woke instead of leaving it asleep. */
        if (m->__type == PTHREAD_MUTEX_NORMAL) {
            int v = xchg(&m->__lock, 2);
            if (v) lock_slow(&m->__lock, 2, 0);
        } else {
            mutex_lock(m, 0);
        }
    } else {
        cond_leave(c);
    }
    return e;
}

int pthread_cond_wait(pthread_cond_t *c, pthread_mutex_t *m) { return cond_wait(c, m, 0); }
int pthread_cond_timedwait(pthread_cond_t *c, pthread_mutex_t *m, const struct timespec *abs) {
    return cond_wait(c, m, abs);
}

int pthread_cond_signal(pthread_cond_t *c) {
    __atomic_add_fetch(&c->__seq, 1, __ATOMIC_SEQ_CST);
    if (c->__waiters) __futex_wake((volatile int *)&c->__seq, 1, K36_FUTEX_HINT_COND, 1);
    return 0;
}

int pthread_cond_broadcast(pthread_cond_t *c) {
    __atomic_add_fetch(&c->__seq, 1, __ATOMIC_SEQ_CST);
    if (c->__waiters) __futex_wake((volatile int *)&c->__seq, 0x7fffffff, K36_FUTEX_HINT_COND, 1);
    return 0;
}

/* ---- once and thread-specific data --------------------------------------------------------- */

int pthread_once(pthread_once_t *once, void (*fn)(void)) {
    for (;;) {
        int s = cas(once, 0, 1);             /* 0 not run, 1 running, 2 done */
        if (s == 2) return 0;
        if (s == 0) {
            fn();
            xchg(once, 2);
            __futex_wake(once, 0x7fffffff, K36_FUTEX_HINT_ONCE, 1);
            return 0;
        }
        __futex_wait(once, 1, 0, K36_FUTEX_HINT_ONCE, 1);
    }
}

int pthread_key_create(pthread_key_t *key, void (*dtor)(void *)) {
    for (int k = 0; k < PTHREAD_KEYS_MAX; k++) {
        if (cas(&key_used[k], 0, 1) == 0) {
            key_dtor[k] = dtor;
            *key = (pthread_key_t)k;
            return 0;
        }
    }
    return EAGAIN;
}

int pthread_key_delete(pthread_key_t key) {
    if (key >= PTHREAD_KEYS_MAX || !key_used[key]) return EINVAL;
    key_dtor[key] = 0;
    key_used[key] = 0;
    return 0;
}

void *pthread_getspecific(pthread_key_t key) {
    return key < PTHREAD_KEYS_MAX ? ((struct __pthread *)pthread_self())->tsd[key] : 0;
}

int pthread_setspecific(pthread_key_t key, const void *v) {
    if (key >= PTHREAD_KEYS_MAX || !key_used[key]) return EINVAL;
    ((struct __pthread *)pthread_self())->tsd[key] = (void *)v;
    return 0;
}
