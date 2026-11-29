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
#endif
