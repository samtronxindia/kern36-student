#ifndef KFS_KERNEL /* user-space test: empty in the kernel build (see wrap.sh) */
/* Freestanding runtime for the process-core tests: _start, output, helpers. */
#include <stdarg.h>
#include "tlib.h"

int t_failures;
int main(int, char **, char **);
char **t_envp;
unsigned long *t_auxv;
long *t_initial_sp;

/* Entry: RSP -> argc, argv..., NULL, envp..., NULL, auxv. Align the stack and call main. */
__asm__(".text\n.global _start\n_start:\n"
        "  xor %ebp, %ebp\n  mov %rsp, %rdi\n  and $-16, %rsp\n  call t_start\n  hlt\n");

__attribute__((used, noreturn)) void t_start(long *sp) {
    t_initial_sp = sp;
    int argc = (int)sp[0];
    char **argv = (char **)(sp + 1);
    char **envp = argv + argc + 1;
    char **e = envp;
    while (*e) e++;
    t_envp = envp;
    t_auxv = (unsigned long *)(e + 1);
    t_exit(main(argc, argv, envp));
}

void *memset(void *d, int c, size_t n) { unsigned char *p = d; while (n--) *p++ = (unsigned char)c; return d; }
void *memcpy(void *d, const void *s, size_t n) { unsigned char *p = d; const unsigned char *q = s; while (n--) *p++ = *q++; return d; }
int memcmp(const void *a, const void *b, size_t n) {
    const unsigned char *p = a, *q = b;
    for (; n; n--, p++, q++) if (*p != *q) return *p - *q;
    return 0;
}
size_t strlen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
int strcmp(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return (unsigned char)*a - (unsigned char)*b; }

static int use_debug = -1;     /* -1 unknown, 0 write(1) works, 1 use debug_puts */

void tputs(const char *s) {
    size_t n = strlen(s);
    if (use_debug != 1) {
        long r = t_write(1, s, n);
        if (r >= 0) { use_debug = 0; return; }
        use_debug = 1;
    }
    sc1(SYS_debug_puts, s);
}

static char *put_num(char *p, char *end, unsigned long v, int base, int neg, int width, char pad) {
    char tmp[24];
    int n = 0;
    do { tmp[n++] = "0123456789abcdef"[v % base]; v /= base; } while (v);
    if (neg) tmp[n++] = '-';
    while (n < width && n < 23) tmp[n++] = pad;
    while (n && p < end) *p++ = tmp[--n];
    return p;
}

void tprintf(const char *fmt, ...) {
    char buf[512], *p = buf, *end = buf + sizeof buf - 1;
    va_list ap;
    va_start(ap, fmt);
    for (; *fmt && p < end; fmt++) {
        if (*fmt != '%') { *p++ = *fmt; continue; }
        fmt++;
        char pad = ' ';
        int width = 0, lng = 0;
        if (*fmt == '0') { pad = '0'; fmt++; }
        while (*fmt >= '0' && *fmt <= '9') width = width * 10 + (*fmt++ - '0');
        while (*fmt == 'l') { lng = 1; fmt++; }
        switch (*fmt) {
        case 'd': { long v = lng ? va_arg(ap, long) : va_arg(ap, int);
                    p = put_num(p, end, v < 0 ? -(unsigned long)v : (unsigned long)v, 10, v < 0, width, pad); break; }
        case 'u': p = put_num(p, end, lng ? va_arg(ap, unsigned long) : va_arg(ap, unsigned), 10, 0, width, pad); break;
        case 'x': p = put_num(p, end, lng ? va_arg(ap, unsigned long) : va_arg(ap, unsigned), 16, 0, width, pad); break;
        case 'p': p = put_num(p, end, (unsigned long)va_arg(ap, void *), 16, 0, width, pad); break;
        case 's': {
            const char *s = va_arg(ap, const char *);
            if (!s) s = "(null)";
            while (*s && p < end) *p++ = *s++;
            break;
        }
        case 'c': *p++ = (char)va_arg(ap, int); break;
        default: *p++ = *fmt; break;
        }
    }
    va_end(ap);
    *p = 0;
    tputs(buf);
}

long now_us(void) {
    struct timespec ts;
    sc2(SYS_clock_gettime, CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}
long now_ms(void) { return now_us() / 1000; }

void sleep_ms(long ms) {
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000 };
    while (t_nanosleep(&ts, &ts) == -EINTR) ;
}

__asm__(".text\n.global t_restorer\nt_restorer:\n  mov $15, %eax\n  syscall\n  hlt\n");
void t_restorer(void);

int install(int sig, void *handler, unsigned long flags) {
    struct k_sigaction a = { handler, flags | SA_RESTORER, (void *)t_restorer, 0 };
    return (int)t_sigaction(sig, &a, 0);
}

int run_child(void (*fn)(void *), void *arg) {
    long pid = t_fork();
    if (pid == 0) { fn(arg); t_exit(0); }
    if (pid < 0) return -1;
    int st = 0;
    t_wait4(pid, &st, 0);
    return st;
}
#endif
