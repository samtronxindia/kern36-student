/* Start-up code and tiny runtime for the freestanding I/O test programs. */
#include "sys.h"

int main(int argc, char **argv, char **envp);

/* Linux process start: argc at (%rsp), then argv[], NULL, envp[], NULL, auxv. */
__asm__(".text\n.global _start\n_start:\n"
        "  xor %rbp, %rbp\n"
        "  mov %rsp, %rdi\n"
        "  and $-16, %rsp\n"
        "  call cstart\n"
        "  hlt\n");

__attribute__((used)) void cstart(long *sp) {
    int argc = (int)sp[0];
    char **argv = (char **)(sp + 1);
    char **envp = argv + argc + 1;
    sys_exit(main(argc, argv, envp));
}

void *memset(void *d, int c, size_t n) {
    unsigned char *p = d;
    while (n--) *p++ = (unsigned char)c;
    return d;
}
void *memcpy(void *d, const void *s, size_t n) {
    unsigned char *p = d;
    const unsigned char *q = s;
    while (n--) *p++ = *q++;
    return d;
}

struct sink { char *buf; size_t cap, pos; };
static void put(struct sink *s, char c) { if (s->pos + 1 < s->cap) s->buf[s->pos] = c; s->pos++; }
static void num(struct sink *s, unsigned long v, int base, int neg, int width, char pad) {
    char t[24];
    int n = 0;
    do { t[n++] = "0123456789abcdef"[v % (unsigned)base]; v /= (unsigned)base; } while (v);
    if (neg) t[n++] = '-';
    while (width-- > n) put(s, pad);
    while (n) put(s, t[--n]);
}

int vfmt(char *buf, size_t cap, const char *f, va_list ap) {
    struct sink s = { buf, cap, 0 };
    for (; *f; f++) {
        if (*f != '%') { put(&s, *f); continue; }
        f++;
        char pad = ' ';
        int width = 0, lng = 0;
        if (*f == '0') { pad = '0'; f++; }
        while (*f >= '0' && *f <= '9') width = width * 10 + (*f++ - '0');
        while (*f == 'l') { lng = 1; f++; }
        switch (*f) {
        case 'd': { long v = lng ? va_arg(ap, long) : va_arg(ap, int);
                    num(&s, v < 0 ? (unsigned long)-v : (unsigned long)v, 10, v < 0, width, pad); break; }
        case 'u': num(&s, lng ? va_arg(ap, unsigned long) : va_arg(ap, unsigned), 10, 0, width, pad); break;
        case 'x': num(&s, lng ? va_arg(ap, unsigned long) : va_arg(ap, unsigned), 16, 0, width, pad); break;
        case 'c': put(&s, (char)va_arg(ap, int)); break;
        case 's': { const char *p = va_arg(ap, const char *); if (!p) p = "(null)"; while (*p) put(&s, *p++); break; }
        case '%': put(&s, '%'); break;
        default: put(&s, '%'); put(&s, *f); break;
        }
    }
    if (cap) buf[s.pos < cap ? s.pos : cap - 1] = 0;
    return (int)s.pos;
}

int fmt(char *buf, size_t cap, const char *f, ...) {
    va_list ap;
    va_start(ap, f);
    int n = vfmt(buf, cap, f, ap);
    va_end(ap);
    return n;
}

int out(const char *f, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, f);
    int n = vfmt(buf, sizeof buf, f, ap);
    va_end(ap);
    if (n > (int)sizeof buf - 1) n = sizeof buf - 1;
    sys_write(1, buf, (size_t)n);
    return n;
}

int t_pass, t_fail;
void t_check(int ok, const char *name, const char *file, int line, long got) {
    if (ok) { t_pass++; out("PASS %s\n", name); }
    else { t_fail++; out("FAIL %s (%s:%d, got %ld)\n", name, file, line, got); }
}
