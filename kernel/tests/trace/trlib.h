/* Tiny freestanding runtime for the tracing tests: raw Linux x86-64 system calls and a
 * _start, no C library. strace must show EXACTLY the system calls these programs make, in
 * order, so nothing else (no libc start-up code) may run. */
#ifndef TRLIB_H
#define TRLIB_H
static inline long sc6(long n, long a, long b, long c, long d, long e, long f) {
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    register long r9 __asm__("r9") = f;
    long ret;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return ret;
}
#define sc1(n, a) sc6(n, (long)(a), 0, 0, 0, 0, 0)
#define sc2(n, a, b) sc6(n, (long)(a), (long)(b), 0, 0, 0, 0)
#define sc3(n, a, b, c) sc6(n, (long)(a), (long)(b), (long)(c), 0, 0, 0)
#define sc4(n, a, b, c, d) sc6(n, (long)(a), (long)(b), (long)(c), (long)(d), 0, 0)

enum { SYS_write = 1, SYS_open = 2, SYS_close = 3, SYS_getpid = 39, SYS_fork = 57,
       SYS_exit = 60, SYS_wait4 = 61, SYS_exit_group = 231 };

static inline unsigned long slen(const char *s) { unsigned long n = 0; while (s[n]) n++; return n; }
static inline void puts1(const char *s) { sc3(SYS_write, 1, s, slen(s)); }

int main(void);
/* The kernel starts us with RSP pointing at argc; keep the stack 16-byte aligned. */
__asm__(".global _start\n_start:\n xor %ebp, %ebp\n and $-16, %rsp\n call main\n"
        " mov %eax, %edi\n mov $231, %eax\n syscall\n hlt\n");
#endif
