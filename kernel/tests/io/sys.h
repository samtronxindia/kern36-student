/* Freestanding support for the I/O test programs: raw Linux x86_64 system calls, a few
 * string helpers, printing, and PASS/FAIL bookkeeping. No libc: these programs test the
 * kernel's ABI directly, so every argument reaches the kernel exactly as written here.
 * Built with the host gcc as static non-PIE ELF at 0x400000 (see Makefile). */
#ifndef IO_TEST_SYS_H
#define IO_TEST_SYS_H
#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>
#include "../../include/kernel/uapi_io.h"
#include "../../include/kernel/kinfo.h"

/* ---- system calls ------------------------------------------------------------------- */
static inline long sc6(long n, long a, long b, long c, long d, long e, long f) {
    register long r10 __asm__("r10") = d, r8 __asm__("r8") = e, r9 __asm__("r9") = f;
    long ret;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return ret;
}
#define sc0(n) sc6(n, 0, 0, 0, 0, 0, 0)
#define sc1(n, a) sc6(n, (long)(a), 0, 0, 0, 0, 0)
#define sc2(n, a, b) sc6(n, (long)(a), (long)(b), 0, 0, 0, 0)
#define sc3(n, a, b, c) sc6(n, (long)(a), (long)(b), (long)(c), 0, 0, 0)
#define sc4(n, a, b, c, d) sc6(n, (long)(a), (long)(b), (long)(c), (long)(d), 0, 0)
#define sc5(n, a, b, c, d, e) sc6(n, (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), 0)

enum {
    SYS_read = 0, SYS_write = 1, SYS_open = 2, SYS_close = 3, SYS_stat = 4, SYS_fstat = 5,
    SYS_lstat = 6, SYS_poll = 7, SYS_lseek = 8, SYS_rt_sigaction = 13, SYS_ioctl = 16,
    SYS_pread64 = 17, SYS_pwrite64 = 18, SYS_readv = 19, SYS_writev = 20, SYS_access = 21,
    SYS_pipe = 22, SYS_dup = 32, SYS_dup2 = 33, SYS_nanosleep = 35, SYS_getpid = 39,
    SYS_fork = 57, SYS_execve = 59, SYS_exit = 60, SYS_wait4 = 61, SYS_kill = 62,
    SYS_fcntl = 72, SYS_fsync = 74, SYS_fdatasync = 75, SYS_truncate = 76, SYS_ftruncate = 77,
    SYS_getcwd = 79, SYS_chdir = 80, SYS_fchdir = 81, SYS_rename = 82, SYS_mkdir = 83,
    SYS_rmdir = 84, SYS_creat = 85, SYS_link = 86, SYS_unlink = 87, SYS_symlink = 88,
    SYS_readlink = 89, SYS_chmod = 90, SYS_fchmod = 91, SYS_chown = 92, SYS_fchown = 93,
    SYS_lchown = 94, SYS_umask = 95, SYS_setpgid = 109, SYS_getpgrp = 111, SYS_setsid = 112,
    SYS_statfs = 137, SYS_fstatfs = 138, SYS_sync = 162, SYS_mount = 165, SYS_umount2 = 166,
    SYS_reboot = 169, SYS_getdents64 = 217, SYS_clock_gettime = 228, SYS_exit_group = 231,
    SYS_openat = 257, SYS_mkdirat = 258, SYS_newfstatat = 262, SYS_unlinkat = 263,
    SYS_renameat = 264, SYS_linkat = 265, SYS_symlinkat = 266, SYS_readlinkat = 267,
    SYS_fchmodat = 268, SYS_faccessat = 269, SYS_utimensat = 280, SYS_dup3 = 292,
    SYS_pipe2 = 293, SYS_k36_kinfo = 1001,
};
enum { EPERM = 1, ENOENT = 2, ESRCH = 3, EINTR = 4, EIO = 5, ENXIO = 6, EBADF = 9,
       ECHILD = 10, EAGAIN = 11, ENOMEM = 12, EACCES = 13, EFAULT = 14, EBUSY = 16,
       EEXIST = 17, EXDEV = 18, ENODEV = 19, ENOTDIR = 20, EISDIR = 21, EINVAL = 22,
       EMFILE = 24, ENOTTY = 25, ENOSPC = 28, ESPIPE = 29, EROFS = 30, EPIPE = 32,
       ERANGE = 34, ENAMETOOLONG = 36, ENOSYS = 38, ENOTEMPTY = 39, ELOOP = 40 };

static inline long sys_read(int fd, void *b, size_t n) { return sc3(SYS_read, fd, b, n); }
static inline long sys_write(int fd, const void *b, size_t n) { return sc3(SYS_write, fd, b, n); }
static inline long sys_open(const char *p, int fl, int mode) { return sc3(SYS_open, p, fl, mode); }
static inline long sys_close(int fd) { return sc1(SYS_close, fd); }
static inline long sys_lseek(int fd, long off, int wh) { return sc3(SYS_lseek, fd, off, wh); }
static inline long sys_fork(void) { return sc0(SYS_fork); }
static inline long sys_getpid(void) { return sc0(SYS_getpid); }
static inline long sys_wait4(int pid, int *st, int opt) { return sc4(SYS_wait4, pid, st, opt, 0); }
static inline long sys_kill(int pid, int sig) { return sc2(SYS_kill, pid, sig); }
static inline long sys_dup2(int a, int b) { return sc2(SYS_dup2, a, b); }
static inline long sys_pipe(int fds[2]) { return sc1(SYS_pipe, fds); }
static inline long sys_ioctl(int fd, unsigned long c, void *a) { return sc3(SYS_ioctl, fd, c, a); }
static inline long sys_execve(const char *p, char *const *av, char *const *ev) { return sc3(SYS_execve, p, av, ev); }
static inline long sys_kinfo(int what, char *b, size_t cap) { return sc3(SYS_k36_kinfo, what, b, cap); }
__attribute__((noreturn)) static inline void sys_exit(int code) {
    sc1(SYS_exit_group, code);
    sc1(SYS_exit, code);
    for (;;) ;
}
struct ts { long sec, nsec; };
static inline void msleep(long ms) {
    struct ts t = { ms / 1000, (ms % 1000) * 1000000 };
    sc2(SYS_nanosleep, &t, 0);
}
static inline long now_ms(void) {
    struct ts t;
    sc2(SYS_clock_gettime, 1 /* CLOCK_MONOTONIC */, &t);
    return t.sec * 1000 + t.nsec / 1000000;
}
#define WIFEXITED(s) (((s) & 0x7f) == 0)
#define WEXITSTATUS(s) (((s) >> 8) & 0xff)
#define WIFSIGNALED(s) (((s) & 0x7f) != 0 && ((s) & 0x7f) != 0x7f)
#define WTERMSIG(s) ((s) & 0x7f)
#define WNOHANG 1

/* Set a signal to SIG_IGN (1) or SIG_DFL (0); struct kernel_sigaction. */
static inline long sig_set(int sig, long handler) {
    struct { long handler; unsigned long flags; long restorer; unsigned long mask; } sa = { handler, 0, 0, 0 };
    return sc4(SYS_rt_sigaction, sig, &sa, 0, 8);
}

/* ---- strings ------------------------------------------------------------------------ */
static inline size_t slen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
static inline int scmp(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return (unsigned char)*a - (unsigned char)*b;
}
static inline int mcmp(const void *a, const void *b, size_t n) {
    const unsigned char *x = a, *y = b;
    for (size_t i = 0; i < n; i++) if (x[i] != y[i]) return x[i] - y[i];
    return 0;
}
static inline const char *sstr(const char *h, const char *n) {
    size_t ln = slen(n);
    for (; *h; h++) if (!mcmp(h, n, ln)) return h;
    return 0;
}
void *memset(void *d, int c, size_t n);
void *memcpy(void *d, const void *s, size_t n);

/* ---- formatted output: %d %u %ld %lu %x %lx %s %c ----------------------------------- */
int vfmt(char *buf, size_t cap, const char *fmt, va_list ap);
int fmt(char *buf, size_t cap, const char *fmt, ...);
int out(const char *fmt, ...);            /* to fd 1 */

/* ---- test bookkeeping ----------------------------------------------------------------- */
extern int t_pass, t_fail;
void t_check(int ok, const char *name, const char *file, int line, long got);
#define CHECK(c, name) t_check(!!(c), name, __FILE__, __LINE__, 0)
#define CHECK_EQ(got, want, name) do { long _g = (long)(got); t_check(_g == (long)(want), name, __FILE__, __LINE__, _g); } while (0)

/* xorshift for the fuzzer and random data */
static inline uint64_t rnd(uint64_t *s) { uint64_t x = *s; x ^= x << 13; x ^= x >> 7; x ^= x << 17; return *s = x; }
#endif
