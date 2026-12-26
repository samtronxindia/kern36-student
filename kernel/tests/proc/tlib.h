/* Tiny freestanding runtime for the process-core test programs (no libc).
 * Raw Linux x86-64 system calls via inline `syscall`; output goes to write(1, ...) and
 * falls back to the kernel's temporary test-only system call 1999 (debug_puts) while the
 * I/O subsystem's write(2) is not available. */
#ifndef TLIB_H
#define TLIB_H
typedef unsigned long size_t;
typedef long ssize_t;
typedef unsigned long uint64_t;
typedef long int64_t;
typedef unsigned int uint32_t;
typedef int int32_t;
typedef unsigned short uint16_t;
typedef unsigned char uint8_t;
#define NULL ((void *)0)

static inline long sc6(long n, long a, long b, long c, long d, long e, long f) {
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    register long r9 __asm__("r9") = f;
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

enum {
    SYS_read = 0, SYS_write = 1, SYS_close = 3, SYS_mmap = 9, SYS_mprotect = 10, SYS_munmap = 11,
    SYS_brk = 12, SYS_rt_sigaction = 13, SYS_rt_sigprocmask = 14, SYS_rt_sigreturn = 15,
    SYS_sched_yield = 24, SYS_madvise = 28, SYS_pause = 34, SYS_nanosleep = 35, SYS_getpid = 39,
    SYS_fork = 57, SYS_vfork = 58, SYS_execve = 59, SYS_exit = 60, SYS_wait4 = 61, SYS_kill = 62,
    SYS_uname = 63, SYS_gettimeofday = 96, SYS_getrlimit = 97, SYS_sysinfo = 99, SYS_getuid = 102,
    SYS_getgid = 104, SYS_setuid = 105, SYS_geteuid = 107, SYS_setpgid = 109, SYS_getppid = 110,
    SYS_getpgrp = 111, SYS_setsid = 112, SYS_getpgid = 121, SYS_getsid = 124, SYS_arch_prctl = 158,
    SYS_settimeofday = 164, SYS_clock_settime = 227, SYS_reboot = 169, SYS_sethostname = 170, SYS_gettid = 186, SYS_tkill = 200, SYS_time = 201,
    SYS_set_tid_address = 218, SYS_clock_gettime = 228, SYS_clock_nanosleep = 230,
    SYS_exit_group = 231, SYS_tgkill = 234, SYS_prlimit64 = 302, SYS_getrandom = 318,
    SYS_k36_procinfo = 1000, SYS_debug_puts = 1999,
};
#define EPERM 1
#define ENOENT 2
#define ESRCH 3
#define EINTR 4
#define E2BIG 7
#define ENOEXEC 8
#define ECHILD 10
#define EAGAIN 11
#define ENOMEM 12
#define EACCES 13
#define EFAULT 14
#define EEXIST 17
#define ENODEV 19
#define EINVAL 22
#define ENOSYS 38
#define ELOOP 40

#define SIGINT 2
#define SIGILL 4
#define SIGTRAP 5
#define SIGBUS 7
#define SIGFPE 8
#define SIGKILL 9
#define SIGUSR1 10
#define SIGSEGV 11
#define SIGUSR2 12
#define SIGPIPE 13
#define SIGALRM 14
#define SIGTERM 15
#define SIGCHLD 17
#define SIGWINCH 28
#define WNOHANG 1
#define WIFEXITED(s) (((s) & 0x7f) == 0)
#define WEXITSTATUS(s) (((s) >> 8) & 0xff)
#define WIFSIGNALED(s) (((s) & 0x7f) != 0 && ((s) & 0x7f) != 0x7f)
#define WTERMSIG(s) ((s) & 0x7f)
#define PROT_NONE 0
#define PROT_READ 1
#define PROT_WRITE 2
#define PROT_EXEC 4
#define MAP_SHARED 1
#define MAP_PRIVATE 2
#define MAP_FIXED 0x10
#define MAP_ANONYMOUS 0x20
#define MAP_FAILED ((void *)-1)
#define CLOCK_REALTIME 0
#define CLOCK_MONOTONIC 1

struct timespec { long tv_sec, tv_nsec; };
struct k_sigaction { void *handler; unsigned long flags; void *restorer; unsigned long mask; };
#define SA_SIGINFO 4
#define SA_RESTORER 0x04000000
#define SA_NODEFER 0x40000000
#define SA_RESETHAND 0x80000000UL
#define SIG_DFL ((void *)0)
#define SIG_IGN ((void *)1)

struct k36_procinfo {
    int32_t pid, ppid, pgid, sid;
    uint32_t uid, state;
    uint64_t vm_bytes, rss_bytes, cpu_ms, start_ms;
    int32_t priority, tty;
    char name[32];
};

/* ---- wrappers ---- */
static inline long t_write(int fd, const void *b, size_t n) { return sc3(SYS_write, fd, b, n); }
static inline __attribute__((noreturn)) void t_exit(int c) { sc1(SYS_exit_group, c); __builtin_unreachable(); }
static inline long t_fork(void) { return sc0(SYS_fork); }
static inline long t_getpid(void) { return sc0(SYS_getpid); }
static inline long t_getppid(void) { return sc0(SYS_getppid); }
static inline long t_wait4(long pid, int *st, long opt) { return sc4(SYS_wait4, pid, st, opt, 0); }
static inline long t_kill(long pid, int sig) { return sc2(SYS_kill, pid, sig); }
static inline long t_yield(void) { return sc0(SYS_sched_yield); }
static inline long t_execve(const char *p, char *const *a, char *const *e) { return sc3(SYS_execve, p, a, e); }
static inline void *t_mmap(void *a, size_t n, int prot, int flags) { return (void *)sc6(SYS_mmap, (long)a, (long)n, prot, flags, -1, 0); }
static inline long t_munmap(void *a, size_t n) { return sc2(SYS_munmap, a, n); }
static inline long t_mprotect(void *a, size_t n, int p) { return sc3(SYS_mprotect, a, n, p); }
static inline long t_brk(void *a) { return sc1(SYS_brk, a); }
static inline long t_sigaction(int s, const struct k_sigaction *a, struct k_sigaction *o) { return sc4(SYS_rt_sigaction, s, a, o, 8); }
static inline long t_sigprocmask(int how, const unsigned long *s, unsigned long *o) { return sc4(SYS_rt_sigprocmask, how, s, o, 8); }
static inline long t_nanosleep(const struct timespec *r, struct timespec *rem) { return sc2(SYS_nanosleep, r, rem); }

/* ---- library (tlib.c) ---- */
void *memset(void *d, int c, size_t n);
void *memcpy(void *d, const void *s, size_t n);
int memcmp(const void *a, const void *b, size_t n);
size_t strlen(const char *s);
int strcmp(const char *a, const char *b);
void tputs(const char *s);
void tprintf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
long now_ms(void);
long now_us(void);
void sleep_ms(long ms);
int install(int sig, void *handler, unsigned long flags);  /* with our restorer */
int run_child(void (*fn)(void *), void *arg);               /* fork, fn, exit(0); returns status */
extern int t_failures;
#define CHECK(c) do { if (!(c)) { tprintf("  CHECK FAILED %s:%d: %s\n", __FILE__, __LINE__, #c); t_failures++; } } while (0)
#define CHECKEQ(a, b) do { long _a = (long)(a), _b = (long)(b); if (_a != _b) { \
    tprintf("  CHECK FAILED %s:%d: %s == %s (%ld != %ld)\n", __FILE__, __LINE__, #a, #b, _a, _b); t_failures++; } } while (0)
extern char **t_envp;
extern unsigned long *t_auxv;
extern long *t_initial_sp;
static inline unsigned long getauxval(unsigned long t) {
    for (unsigned long *a = t_auxv; a[0]; a += 2) if (a[0] == t) return a[1];
    return 0;
}
#endif
