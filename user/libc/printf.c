/* printf.c - the formatting engine behind printf, fprintf, snprintf, dprintf, asprintf...
 *
 * __vformat() walks the format string and sends text to a "sink" (a callback), so one engine
 * serves strings, FILE streams and file descriptors. A conversion specification is
 *     %[flags][width][.precision][length]conversion
 * flags: '-' left-justify, '+' always a sign, ' ' space for a positive sign, '#' alternate
 * form, '0' pad with zeros; width/precision: digits or '*'; length: hh h l ll j z t L;
 * conversions: d i u o x X c s p n % and, with floating point enabled, f F e E g G.
 * Floating point conversions are formatted exactly (see fmt_float.c). */
#include <stdio.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <unistd.h>
#include "internal.h"

enum { F_LEFT = 1, F_PLUS = 2, F_SPACE = 4, F_ALT = 8, F_ZERO = 16 };
enum { L_NONE, L_HH, L_H, L_L, L_LL, L_J, L_Z, L_T, L_BIGL };

static void put(struct __fmt_sink *s, const char *p, size_t n) {
    if (n) s->put(s, p, n);
    s->count += n;
}

static void pad(struct __fmt_sink *s, char c, long n) {
    char buf[32];
    memset(buf, c, sizeof buf);
    while (n > 0) {
        size_t k = n > (long)sizeof buf ? sizeof buf : (size_t)n;
        put(s, buf, k);
        n -= (long)k;
    }
}

/* Emit  [left spaces][prefix][zeros][body][right spaces]  for a field of `width`. */
static void field(struct __fmt_sink *s, int flags, int width, const char *prefix, size_t plen,
                  long zeros, const char *body, size_t blen) {
    long total = (long)plen + zeros + (long)blen;
    long fill = width > total ? width - total : 0;
    if (!(flags & F_LEFT) && (flags & F_ZERO)) { zeros += fill; fill = 0; }
    if (!(flags & F_LEFT)) pad(s, ' ', fill);
    put(s, prefix, plen);
    pad(s, '0', zeros);
    put(s, body, blen);
    if (flags & F_LEFT) pad(s, ' ', fill);
}

static void fmt_int(struct __fmt_sink *s, uintmax_t v, int neg, int base, int upper, int flags,
                    int width, int prec, char conv) {
    char buf[72], *end = buf + sizeof buf, *p = end;
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    while (v) { *--p = digits[v % (unsigned)base]; v /= (unsigned)base; }
    size_t len = (size_t)(end - p);
    char prefix[3];
    size_t plen = 0;
    if (neg) prefix[plen++] = '-';
    else if (flags & F_PLUS) prefix[plen++] = '+';
    else if (flags & F_SPACE) prefix[plen++] = ' ';
    /* One "0x" at most: %#p must not add a second one (prefix holds a sign and "0x"). */
    if (conv == 'p' || ((flags & F_ALT) && base == 16 && len)) { prefix[plen++] = '0'; prefix[plen++] = upper ? 'X' : 'x'; }
    long zeros = 0;
    if (prec >= 0) {
        flags &= ~F_ZERO; /* a precision turns off zero padding for integers */
        if ((long)len < prec) zeros = prec - (long)len;
    } else if (len == 0) {
        zeros = 1;        /* the value 0 with default precision prints as "0" */
    }
    if ((flags & F_ALT) && base == 8 && zeros == 0 && (len == 0 || *p != '0')) zeros = 1;
    field(s, flags, width, prefix, plen, zeros, p, len);
}

int __vformat(struct __fmt_sink *s, const char *fmt, va_list ap0) {
    va_list ap;
    va_copy(ap, ap0);
    while (*fmt) {
        if (*fmt != '%') {
            const char *e = strchrnul(fmt, '%');
            put(s, fmt, (size_t)(e - fmt));
            fmt = e;
            continue;
        }
        const char *start = fmt++;
        int flags = 0, width = 0, prec = -1, len = L_NONE;
        for (;; fmt++) {
            if (*fmt == '-') flags |= F_LEFT;
            else if (*fmt == '+') flags |= F_PLUS;
            else if (*fmt == ' ') flags |= F_SPACE;
            else if (*fmt == '#') flags |= F_ALT;
            else if (*fmt == '0') flags |= F_ZERO;
            else break;
        }
        if (*fmt == '*') {
            width = va_arg(ap, int);
            if (width < 0) { flags |= F_LEFT; width = width == -2147483647 - 1 ? 2147483647 : -width; }
            fmt++;
        } else {
            while (*fmt >= '0' && *fmt <= '9') width = width * 10 + (*fmt++ - '0');
        }
        if (*fmt == '.') {
            fmt++;
            prec = 0;
            if (*fmt == '*') { prec = va_arg(ap, int); if (prec < 0) prec = -1; fmt++; }
            else while (*fmt >= '0' && *fmt <= '9') prec = prec * 10 + (*fmt++ - '0');
        }
        switch (*fmt) {
        case 'h': fmt++; if (*fmt == 'h') { len = L_HH; fmt++; } else len = L_H; break;
        case 'l': fmt++; if (*fmt == 'l') { len = L_LL; fmt++; } else len = L_L; break;
        case 'q': fmt++; len = L_LL; break;
        case 'j': fmt++; len = L_J; break;
        case 'z': fmt++; len = L_Z; break;
        case 't': fmt++; len = L_T; break;
        case 'L': fmt++; len = L_BIGL; break;
        }
        char conv = *fmt;
        if (!conv) { put(s, start, (size_t)(fmt - start)); break; }
        fmt++;
        switch (conv) {
        case 'd': case 'i': {
            intmax_t v;
            switch (len) {
            case L_HH: v = (signed char)va_arg(ap, int); break;
            case L_H: v = (short)va_arg(ap, int); break;
            case L_L: case L_LL: case L_J: case L_Z: case L_T: v = va_arg(ap, long); break;
            default: v = va_arg(ap, int); break;
            }
            uintmax_t u = v < 0 ? -(uintmax_t)v : (uintmax_t)v;
            fmt_int(s, u, v < 0, 10, 0, flags, width, prec, conv);
            break;
        }
        case 'u': case 'o': case 'x': case 'X': {
            uintmax_t v;
            switch (len) {
            case L_HH: v = (unsigned char)va_arg(ap, unsigned); break;
            case L_H: v = (unsigned short)va_arg(ap, unsigned); break;
            case L_L: case L_LL: case L_J: case L_Z: case L_T: v = va_arg(ap, unsigned long); break;
            default: v = va_arg(ap, unsigned); break;
            }
            int base = conv == 'u' ? 10 : conv == 'o' ? 8 : 16;
            fmt_int(s, v, 0, base, conv == 'X', flags & ~(F_PLUS | F_SPACE), width, prec, conv);
            break;
        }
        case 'p': {
            void *p = va_arg(ap, void *);
            if (!p) { field(s, flags & ~F_ZERO, width, "", 0, 0, "(nil)", 5); break; }
            fmt_int(s, (uintptr_t)p, 0, 16, 0, flags, width, prec, 'p');
            break;
        }
        case 'c': {
            char c = (char)va_arg(ap, int);
            field(s, flags & ~F_ZERO, width, "", 0, 0, &c, 1);
            break;
        }
        case 's': {
            const char *str = va_arg(ap, const char *);
            if (!str) str = prec < 0 || prec >= 6 ? "(null)" : "";
            size_t n = prec >= 0 ? strnlen(str, (size_t)prec) : strlen(str);
            field(s, flags & ~F_ZERO, width, "", 0, 0, str, n);
            break;
        }
        case 'n': {
            void *p = va_arg(ap, void *);
            switch (len) {
            case L_HH: *(signed char *)p = (signed char)s->count; break;
            case L_H: *(short *)p = (short)s->count; break;
            case L_L: case L_LL: case L_J: case L_Z: case L_T: *(long *)p = (long)s->count; break;
            default: *(int *)p = (int)s->count; break;
            }
            break;
        }
        case '%':
            put(s, "%", 1);
            break;
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A': {
#ifndef __K36_NO_FLOAT
            double v = len == L_BIGL ? (double)va_arg(ap, long double) : va_arg(ap, double);
            char body[1100];
            int fl = (flags & F_ALT ? __FMT_ALT : 0) | (conv >= 'A' && conv <= 'Z' ? __FMT_UPPER : 0);
            char lc = (char)(conv | 0x20);
            if (lc == 'a') lc = 'e'; /* hexadecimal floats are not supported: decimal instead */
            int neg = __builtin_signbit(v) != 0;
            int n = __fmt_double(body, sizeof body, neg ? -v : v, lc, prec < 0 ? 6 : prec, fl);
            char prefix[1];
            size_t plen = 0;
            if (neg) prefix[plen++] = '-';
            else if (flags & F_PLUS) prefix[plen++] = '+';
            else if (flags & F_SPACE) prefix[plen++] = ' ';
            if (__builtin_isinf(v) || __builtin_isnan(v)) flags &= ~F_ZERO;
            field(s, flags, width, prefix, plen, 0, body, (size_t)n);
#else
            /* Built without floating point (USER_FPU=0): the argument cannot even be read
             * from the va_list, so print the specification itself. */
            put(s, start, (size_t)(fmt - start));
            (void)len;
#endif
            break;
        }
        default:
            /* Unknown conversion: print it unchanged, like glibc. */
            put(s, start, (size_t)(fmt - start));
            break;
        }
    }
    va_end(ap);
    return s->count > 2147483647u ? -1 : (int)s->count;
}

/* ---- string sinks ----------------------------------------------------------------- */
struct strbuf { char *p; size_t cap, len; };

static void str_put(struct __fmt_sink *s, const char *p, size_t n) {
    struct strbuf *b = s->ctx;
    if (b->len < b->cap) {
        size_t k = b->cap - b->len < n ? b->cap - b->len : n;
        memcpy(b->p + b->len, p, k);
    }
    b->len += n;
}

int vsnprintf(char *restrict out, size_t n, const char *restrict fmt, va_list ap) {
    struct strbuf b = { out, n ? n - 1 : 0, 0 };
    struct __fmt_sink s = { str_put, 0, &b };
    int r = __vformat(&s, fmt, ap);
    if (n) out[b.len < b.cap ? b.len : b.cap] = 0;
    return r;
}

int snprintf(char *restrict out, size_t n, const char *restrict fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(out, n, fmt, ap);
    va_end(ap);
    return r;
}

int vsprintf(char *restrict out, const char *restrict fmt, va_list ap) {
    return vsnprintf(out, (size_t)-1 / 2, fmt, ap);
}

int sprintf(char *restrict out, const char *restrict fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = vsprintf(out, fmt, ap);
    va_end(ap);
    return r;
}

/* Growing buffer for asprintf. */
struct dynbuf { char *p; size_t cap, len; int failed; };

static void dyn_put(struct __fmt_sink *s, const char *p, size_t n) {
    struct dynbuf *b = s->ctx;
    if (b->failed) return;
    if (b->len + n + 1 > b->cap) {
        size_t nc = b->cap ? b->cap : 64;
        while (nc < b->len + n + 1) nc *= 2;
        char *q = realloc(b->p, nc);
        if (!q) { b->failed = 1; return; }
        b->p = q;
        b->cap = nc;
    }
    memcpy(b->p + b->len, p, n);
    b->len += n;
}

int vasprintf(char **out, const char *fmt, va_list ap) {
    struct dynbuf b = { 0, 0, 0, 0 };
    struct __fmt_sink s = { dyn_put, 0, &b };
    dyn_put(&s, "", 0);
    int r = __vformat(&s, fmt, ap);
    if (b.failed || !b.p) { free(b.p); *out = 0; errno = ENOMEM; return -1; }
    b.p[b.len] = 0;
    *out = b.p;
    return r;
}

int asprintf(char **out, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = vasprintf(out, fmt, ap);
    va_end(ap);
    return r;
}

/* dprintf: format in 512-byte pieces straight to a file descriptor. */
struct fdbuf { int fd; size_t len; int err; char buf[512]; };

static void fd_flush(struct fdbuf *b) {
    size_t off = 0;
    while (off < b->len && !b->err) {
        ssize_t w = write(b->fd, b->buf + off, b->len - off);
        if (w < 0) { if (errno == EINTR) continue; b->err = 1; break; }
        off += (size_t)w;
    }
    b->len = 0;
}

static void fd_put(struct __fmt_sink *s, const char *p, size_t n) {
    struct fdbuf *b = s->ctx;
    while (n) {
        if (b->len == sizeof b->buf) fd_flush(b);
        size_t k = sizeof b->buf - b->len < n ? sizeof b->buf - b->len : n;
        memcpy(b->buf + b->len, p, k);
        b->len += k; p += k; n -= k;
    }
}

int vdprintf(int fd, const char *restrict fmt, va_list ap) {
    struct fdbuf b;
    b.fd = fd; b.len = 0; b.err = 0;
    struct __fmt_sink s = { fd_put, 0, &b };
    int r = __vformat(&s, fmt, ap);
    fd_flush(&b);
    return b.err ? -1 : r;
}

int dprintf(int fd, const char *restrict fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = vdprintf(fd, fmt, ap);
    va_end(ap);
    return r;
}
