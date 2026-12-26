/* libc/internal.h - private to libk36c: raw system calls and shared internals.
 *
 * The kern36 system call ABI is Linux x86_64's: number in RAX, arguments in RDI, RSI, RDX,
 * R10, R8, R9, `syscall` instruction, result in RAX; a value in -4095..-1 is -errno.
 * The CPU itself overwrites RCX (return RIP) and R11 (saved RFLAGS), so they are clobbered. */
#ifndef LIBC_INTERNAL_H
#define LIBC_INTERNAL_H
#include <stddef.h>
#include <stdint.h>
#include <sys/syscall.h>

static inline long __sc6(long n, long a, long b, long c, long d, long e, long f) {
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    register long r9 __asm__("r9") = f;
    long ret;
    __asm__ volatile("syscall"
                     : "=a"(ret)
                     : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return ret;
}
#define __sc0(n)             __sc6(n, 0, 0, 0, 0, 0, 0)
#define __sc1(n, a)          __sc6(n, (long)(a), 0, 0, 0, 0, 0)
#define __sc2(n, a, b)       __sc6(n, (long)(a), (long)(b), 0, 0, 0, 0)
#define __sc3(n, a, b, c)    __sc6(n, (long)(a), (long)(b), (long)(c), 0, 0, 0)
#define __sc4(n, a, b, c, d) __sc6(n, (long)(a), (long)(b), (long)(c), (long)(d), 0, 0)
#define __sc5(n, a, b, c, d, e) __sc6(n, (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), 0)

/* Convert a raw result to the C convention: -1 with errno set, or the value. */
long __sys_ret(long r);

/* Set by the start-up code. */
extern char **environ;
extern const char *__progname;
extern unsigned long __page_size;

/* stdio flushes its streams at exit through this hook (set when stdio is first used). */
extern void (*__stdio_exit_hook)(void);

/* The printf engine: formats into a sink. */
struct __fmt_sink {
    void (*put)(struct __fmt_sink *s, const char *p, size_t n);
    size_t count;   /* characters produced so far (what printf returns) */
    void *ctx;
};
#include <stdarg.h>
int __vformat(struct __fmt_sink *s, const char *fmt, va_list ap);

/* Floating point formatting (libc/fmt_float.c): returns length written to out (cap >= 512
 * is enough for any %e/%g, %f needs up to 330 + precision). Only with USER_FPU=1. */
#ifndef __K36_NO_FLOAT
int __fmt_double(char *out, size_t cap, double v, char conv, int prec, int flags);
#endif
#define __FMT_ALT 1   /* '#' */
#define __FMT_UPPER 2

/* ---- threads (libc/pthread.c) ------------------------------------------------------------
 * The thread control block. FS base points at it (x86-64 TLS ABI: %fs:0 holds the block's
 * own address), so __pthread_self() is one instruction. Until the first pthread_create
 * the program has one thread, FS base is 0 and nothing here is used: __libc_threaded is 0,
 * errno is a plain static int and the C library takes no locks. */
struct __pthread {
    struct __pthread *self;          /* %fs:0 */
    volatile int tid;                /* the kernel's thread id; the kernel writes 0 here and
                                      * wakes the futex when the thread ends (join waits) */
    volatile int detach_state;       /* DT_JOINABLE, DT_DETACHED, DT_EXITING */
    int errno_val;
    int pad;
    void *(*start)(void *);
    void *arg;
    void *result;
    void *map;                       /* the mmap'ed stack (+ this block); NULL: main thread */
    size_t map_size;
    struct __pthread *next;          /* the list of joinable and detached threads (pthread.c) */
    void *tsd[64];                   /* pthread_setspecific values (PTHREAD_KEYS_MAX) */
};
#define DT_JOINABLE 0
#define DT_DETACHED 1
#define DT_EXITING  2
extern int __libc_threaded;
#include <sys/types.h>
extern pid_t (*__libc_fork_hook)(void);   /* set by the first pthread_create */
/* Atomic compare-and-swap (returns the value that was there) and exchange. */
static inline int __libc_cas(volatile int *p, int old, int new_) {
    __atomic_compare_exchange_n(p, &old, new_, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return old;
}
static inline int __libc_xchg(volatile int *p, int v) { return __atomic_exchange_n(p, v, __ATOMIC_SEQ_CST); }
/* Only valid once __libc_threaded is 1 (before that FS base is 0 and %fs:0 faults). The
 * asm is volatile so the compiler cannot hoist the load above that test: a plain asm is
 * treated as a pure, cheap computation, and GCC moved it ahead of "if (!__libc_threaded)"
 * into code that runs before any thread exists (SIGSEGV at address 0). */
static inline struct __pthread *__pthread_self(void) {
    struct __pthread *t;
    __asm__ volatile("mov %%fs:0, %0" : "=r"(t));
    return t;
}
/* futex(2) with kern36's hint for lockwatch (K36_FUTEX_HINT_*, <k36_trace.h>); timeout is
 * relative. Private: the word is not shared with another process. */
long __futex_wait(volatile int *addr, int val, const void *rel_timeout, int hint, int priv);
long __futex_wake(volatile int *addr, int n, int hint, int priv);

/* The C library's own lock (malloc, stdio): recursive, futex-based, and free when the
 * program has one thread. */
struct __libc_lock { volatile int word; volatile int owner; int count; };
void __libc_lock(struct __libc_lock *l);
void __libc_unlock(struct __libc_lock *l);
int __libc_trylock(struct __libc_lock *l);     /* 1 if taken (or already ours) */
int __libc_lock_unless(struct __libc_lock *l, volatile int *skip);  /* threadlib.c */
void __libc_lock_poke(struct __libc_lock *l);
extern struct __libc_lock __malloc_lock, __stdio_lock;
#endif
