/* threadlib.c - the parts of thread support that every program links: errno, the C
 * library's own lock (malloc, stdio) and the futex calls. Everything else about threads is
 * in pthread.c, which only programs that use pthreads link (it is a static library: an
 * object file is linked only if something in it is needed).
 *
 * Until the first pthread_create, __libc_threaded is 0: errno is __errno_main, and the
 * lock functions return at once (one test), so a program with one thread makes the same
 * system calls and touches the same memory as before threads existed. */
#include <errno.h>
#include <sys/types.h>
#include <k36_trace.h>
#include "internal.h"

#define FUTEX_WAIT 0
#define FUTEX_WAKE 1
#define FUTEX_PRIVATE 128

/* These three are read or written by programs that never create a thread (every printf
 * tests __libc_threaded, a failing system call sets errno). They are put in .data, the
 * program's first, always present data page, not in .bss: there they could land on a bss
 * page the program never touched before threads existed, and pagewatch would show an extra
 * page fault in every program (kernel/tests/observe-vm counts them exactly). */
#define HOT __attribute__((section(".data.libc_hot")))
int __libc_threaded HOT;
pid_t (*__libc_fork_hook)(void) HOT;     /* pthread.c: fork() with threads */
static int __errno_main HOT;

int *__errno_location(void) {
    return __libc_threaded ? &__pthread_self()->errno_val : &__errno_main;
}

long __futex_wait(volatile int *addr, int val, const void *rel_timeout, int hint, int priv) {
    return __sc6(SYS_futex, (long)addr, FUTEX_WAIT | (priv ? FUTEX_PRIVATE : 0), val,
                 (long)rel_timeout, 0, K36_FUTEX_HINT(hint));
}

long __futex_wake(volatile int *addr, int n, int hint, int priv) {
    return __sc6(SYS_futex, (long)addr, FUTEX_WAKE | (priv ? FUTEX_PRIVATE : 0), n, 0, 0,
                 K36_FUTEX_HINT(hint));
}

/* The C library's own lock: recursive, so that malloc's checker may print with stdio and
 * stdio may call malloc while holding their locks. Owner = the thread id. Costs one test
 * without threads. */
struct __libc_lock __malloc_lock, __stdio_lock;

void __libc_lock(struct __libc_lock *l) {
    if (!__libc_threaded) return;
    int me = __pthread_self()->tid;
    if (l->owner == me) { l->count++; return; }
    int c = __libc_cas(&l->word, 0, 1);
    if (c) {
        if (c != 2) c = __libc_xchg(&l->word, 2);
        while (c) {
            __futex_wait(&l->word, 2, 0, K36_FUTEX_HINT_LOCK, 1);
            c = __libc_xchg(&l->word, 2);
        }
    }
    l->owner = me;
    l->count = 1;
}

int __libc_trylock(struct __libc_lock *l) {
    if (!__libc_threaded) return 1;
    int me = __pthread_self()->tid;
    if (l->owner == me) { l->count++; return 1; }
    if (__libc_cas(&l->word, 0, 1)) return 0;
    l->owner = me;
    l->count = 1;
    return 1;
}

void __libc_unlock(struct __libc_lock *l) {
    if (!__libc_threaded) return;
    if (--l->count > 0) return;
    l->owner = 0;
    if (__libc_xchg(&l->word, 0) == 2) __futex_wake(&l->word, 1, K36_FUTEX_HINT_LOCK, 1);
}
