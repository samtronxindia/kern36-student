/* scanf.c - sscanf/fscanf/scanf.
 * Supported: whitespace, literal characters, %%, %d %i %u %o %x %X %c %s %[set] %[^set] %n %p,
 * with assignment suppression '*', maximum field width and the length modifiers hh h l ll
 * j z t; with floating point enabled also %f %e %g %a (and %lf, %Lf). Input comes through a
 * small reader so the same code serves strings and FILE streams. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdint.h>
#include <stdarg.h>

struct reader {
    FILE *f;            /* or NULL for a string */
    const char *s;
    size_t pos;         /* characters consumed (for %n) */
    int eof;
};

static int rd_get(struct reader *r) {
    int c;
    if (r->f) c = fgetc(r->f);
    else c = *r->s ? (unsigned char)*r->s++ : EOF;
    if (c == EOF) r->eof = 1;
    else r->pos++;
    return c;
}

static void rd_unget(struct reader *r, int c) {
    if (c == EOF) return;
    if (r->f) ungetc(c, r->f);
    else r->s--;
    r->pos--;
}

static void store_int(void *p, int len, uintmax_t v) {
    switch (len) {
    case 1: *(signed char *)p = (signed char)v; break;
    case 2: *(short *)p = (short)v; break;
    case 4: case 5: case 6: case 7: case 8: *(long *)p = (long)v; break;
    default: *(int *)p = (int)v; break;
    }
}

static int vscan(struct reader *r, const char *fmt, va_list ap) {
    int assigned = 0, matched_any = 0;
    while (*fmt) {
        if (isspace((unsigned char)*fmt)) {
            int c;
            while (isspace(c = rd_get(r))) {}
            rd_unget(r, c);
            fmt++;
            continue;
        }
        if (*fmt != '%' || fmt[1] == '%') {
            if (*fmt == '%') fmt++;
            int c = rd_get(r);
            if (*fmt == '%') { while (isspace(c)) c = rd_get(r); }
            if (c != (unsigned char)*fmt) { rd_unget(r, c); goto done; }
            fmt++;
            continue;
        }
        fmt++;
        int suppress = 0, width = 0, len = 0;
        if (*fmt == '*') { suppress = 1; fmt++; }
        while (isdigit((unsigned char)*fmt)) width = width * 10 + (*fmt++ - '0');
        switch (*fmt) {
        case 'h': fmt++; if (*fmt == 'h') { len = 1; fmt++; } else len = 2; break;
        case 'l': fmt++; if (*fmt == 'l') { len = 5; fmt++; } else len = 4; break;
        case 'L': fmt++; len = 8; break;
        case 'j': case 'z': case 't': fmt++; len = 6; break;
        }
        char conv = *fmt++;
        if (!conv) break;
        if (conv == 'n') {
            if (!suppress) store_int(va_arg(ap, void *), len, r->pos);
            continue;
        }
        if (conv != 'c' && conv != '[') {
            int c;
            while (isspace(c = rd_get(r))) {}
            rd_unget(r, c);
        }
        if (r->eof && !matched_any) return EOF;
        switch (conv) {
        case 'd': case 'i': case 'u': case 'o': case 'x': case 'X': case 'p': {
            int base = conv == 'd' || conv == 'u' ? 10 : conv == 'o' ? 8 : conv == 'i' ? 0 : 16;
            if (conv == 'p') len = 4;
            char buf[80];
            int n = 0, max = width ? width : 79, c;
            if (max > 79) max = 79;
            c = rd_get(r);
            if ((c == '-' || c == '+') && n < max) { buf[n++] = (char)c; c = rd_get(r); }
            if (c == '0' && n < max && (base == 0 || base == 16)) {
                buf[n++] = (char)c;
                c = rd_get(r);
                if ((c == 'x' || c == 'X') && n < max) {
                    int c2 = rd_get(r);
                    if (isxdigit(c2)) { buf[n++] = (char)c; c = c2; base = 16; }
                    else { rd_unget(r, c2); rd_unget(r, c); c = rd_get(r); } /* "0x" then a non-digit: just "0" */
                } else if (base == 0) base = 8;
            }
            if (base == 0) base = 10;
            while (n < max && c != EOF) {
                int d = isdigit(c) ? c - '0' : isalpha(c) ? tolower(c) - 'a' + 10 : 99;
                if (d >= base) break;
                buf[n++] = (char)c;
                c = rd_get(r);
            }
            rd_unget(r, c);
            buf[n] = 0;
            int digits = 0;
            for (int i = 0; i < n; i++) if (isxdigit((unsigned char)buf[i])) digits = 1;
            if (!digits) goto done;
            uintmax_t v = (conv == 'd' || conv == 'i') ? (uintmax_t)strtoll(buf, 0, base)
                                                       : strtoull(buf, 0, base);
            if (!suppress) { store_int(va_arg(ap, void *), len, v); assigned++; }
            matched_any = 1;
            break;
        }
        case 'c': {
            int n = width ? width : 1;
            char *out = suppress ? 0 : va_arg(ap, char *);
            for (int i = 0; i < n; i++) {
                int c = rd_get(r);
                if (c == EOF) { if (i == 0) goto done; break; }
                if (out) out[i] = (char)c;
            }
            if (!suppress) assigned++;
            matched_any = 1;
            break;
        }
        case 's': {
            char *out = suppress ? 0 : va_arg(ap, char *);
            int n = 0, c = EOF;
            while ((!width || n < width) && (c = rd_get(r)) != EOF && !isspace(c)) {
                if (out) out[n] = (char)c;
                n++;
            }
            if (n && (!width || n < width)) rd_unget(r, c);
            else if (!n) { rd_unget(r, c); goto done; }
            if (out) { out[n] = 0; assigned++; }
            matched_any = 1;
            break;
        }
        case '[': {
            unsigned char set[256];
            int neg = 0;
            if (*fmt == '^') { neg = 1; fmt++; }
            memset(set, 0, sizeof set);
            if (*fmt == ']') { set[']'] = 1; fmt++; }
            while (*fmt && *fmt != ']') {
                if (fmt[1] == '-' && fmt[2] && fmt[2] != ']') {
                    for (int c = (unsigned char)fmt[0]; c <= (unsigned char)fmt[2]; c++) set[c] = 1;
                    fmt += 3;
                } else set[(unsigned char)*fmt++] = 1;
            }
            if (*fmt == ']') fmt++;
            char *out = suppress ? 0 : va_arg(ap, char *);
            int n = 0, c = 0;
            while ((!width || n < width) && (c = rd_get(r)) != EOF && (set[c] ^ neg)) {
                if (out) out[n] = (char)c;
                n++;
            }
            if (c != EOF && (!width || n < width)) rd_unget(r, c);
            if (!n) goto done;
            if (out) { out[n] = 0; assigned++; }
            matched_any = 1;
            break;
        }
#ifndef __K36_NO_FLOAT
        case 'f': case 'e': case 'g': case 'E': case 'G': case 'a': case 'F': {
            char buf[128];
            int n = 0, max = width ? width : 127, c;
            if (max > 127) max = 127;
            /* collect characters that can be part of a number, then let strtod judge */
            while (n < max && (c = rd_get(r)) != EOF) {
                if (isdigit(c) || c == '.' || c == 'e' || c == 'E' || c == 'x' || c == 'X' ||
                    ((c == '-' || c == '+') && (n == 0 || buf[n - 1] == 'e' || buf[n - 1] == 'E')) ||
                    (isxdigit(c) && n > 1 && (buf[1] == 'x' || buf[1] == 'X' || buf[2] == 'x')) ||
                    strchr("infatyINFATY", c)) buf[n++] = (char)c;
                else { rd_unget(r, c); break; }
            }
            buf[n] = 0;
            char *end;
            double v = strtod(buf, &end);
            if (end == buf) goto done;
            /* give back what strtod did not use (only possible for string input) */
            for (char *q = buf + n; q > end; q--) rd_unget(r, (unsigned char)q[-1]);
            if (!suppress) {
                void *p = va_arg(ap, void *);
                if (len == 4) *(double *)p = v;
                else if (len == 8) *(long double *)p = v;
                else *(float *)p = (float)v;
                assigned++;
            }
            matched_any = 1;
            break;
        }
#endif
        default:
            goto done;
        }
    }
done:
    if (!matched_any && r->eof && assigned == 0) return EOF;
    return assigned;
}

int vsscanf(const char *restrict s, const char *restrict fmt, va_list ap) {
    struct reader r = { 0, s, 0, 0 };
    return vscan(&r, fmt, ap);
}
int sscanf(const char *restrict s, const char *restrict fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsscanf(s, fmt, ap);
    va_end(ap);
    return n;
}
int vfscanf(FILE *restrict f, const char *restrict fmt, va_list ap) {
    struct reader r = { f, 0, 0, 0 };
    return vscan(&r, fmt, ap);
}
int fscanf(FILE *restrict f, const char *restrict fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vfscanf(f, fmt, ap);
    va_end(ap);
    return n;
}
int vscanf(const char *restrict fmt, va_list ap) { return vfscanf(stdin, fmt, ap); }
int scanf(const char *restrict fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vfscanf(stdin, fmt, ap);
    va_end(ap);
    return n;
}
