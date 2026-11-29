/* fmt_float.c - exact decimal formatting of doubles for printf's %f, %e and %g.
 *
 * A finite double is exactly  m * 2^e  (m < 2^53). We compute its exact decimal digits with
 * a small big-integer in base 10^9:
 *   e >= 0:  N = m * 2^e                    -> the value is N
 *   e <  0:  N = m * 5^-e                   -> the value is N / 10^-e  (since 2^-e = 10^-e / 5^-e)
 * so the digits of N, with the decimal point moved, are the exact value (at most ~770
 * digits). Rounding to the requested precision is then done on the digit string with
 * round-half-to-even on the exact value, which is what glibc does, so the output matches
 * Linux printf digit for digit. Built only when floating point is enabled (USER_FPU=1). */
#include <stdint.h>
#include <string.h>
#include "internal.h"

#ifndef __K36_NO_FLOAT
#define LIMBS 96            /* 96 * 9 = 864 decimal digits, more than the 767 needed */
#define BASE 1000000000u

struct decimal {
    char d[LIMBS * 9 + 2];  /* digits '0'..'9', most significant first */
    int n;                  /* number of digits */
    int dp;                 /* value = 0.d[0]d[1]... * 10^dp */
};

/* big *= mul (mul < 2^32), little-endian base-10^9 limbs. */
static void big_mul(uint32_t *big, int *len, uint32_t mul) {
    uint64_t carry = 0;
    for (int i = 0; i < *len; i++) {
        uint64_t v = (uint64_t)big[i] * mul + carry;
        big[i] = (uint32_t)(v % BASE);
        carry = v / BASE;
    }
    while (carry) { big[(*len)++] = (uint32_t)(carry % BASE); carry /= BASE; }
}

static void to_decimal(double v, struct decimal *out) {
    uint64_t bits;
    memcpy(&bits, &v, sizeof bits);
    int ex = (int)(bits >> 52 & 0x7ff);
    uint64_t m = bits & ((1ull << 52) - 1);
    if (ex) { m |= 1ull << 52; ex -= 1075; } else ex = -1074;
    if (m == 0) { out->d[0] = '0'; out->n = 1; out->dp = 1; return; }

    uint32_t big[LIMBS];
    int len = 0;
    while (m) { big[len++] = (uint32_t)(m % BASE); m /= BASE; }
    if (ex >= 0) {
        int k = ex;
        while (k >= 29) { big_mul(big, &len, 1u << 29); k -= 29; }
        if (k) big_mul(big, &len, 1u << k);
    } else {
        int k = -ex;
        while (k >= 13) { big_mul(big, &len, 1220703125u); k -= 13; } /* 5^13 */
        uint32_t p = 1;
        while (k--) p *= 5;
        if (p > 1) big_mul(big, &len, p);
    }
    /* Print limbs: the top one without leading zeros, the rest as 9 digits each. */
    char *o = out->d;
    uint32_t top = big[len - 1];
    char tmp[10];
    int t = 0;
    do { tmp[t++] = (char)('0' + top % 10); top /= 10; } while (top);
    while (t) *o++ = tmp[--t];
    for (int i = len - 2; i >= 0; i--) {
        uint32_t x = big[i];
        for (int j = 8; j >= 0; j--) { o[j] = (char)('0' + x % 10); x /= 10; }
        o += 9;
    }
    out->n = (int)(o - out->d);
    out->dp = out->n + (ex < 0 ? ex : 0);
    while (out->n > 1 && out->d[out->n - 1] == '0') out->n--; /* drop trailing zeros */
}

/* Keep `keep` significant digits, rounding half to even on the exact value. */
static void round_digits(struct decimal *x, int keep) {
    if (keep >= x->n) return;
    if (keep < 0) { x->d[0] = '0'; x->n = 1; x->dp = 1; return; }
    int up;
    char r = x->d[keep];
    if (r > '5') up = 1;
    else if (r < '5') up = 0;
    else {
        up = 0;
        for (int i = keep + 1; i < x->n; i++) if (x->d[i] != '0') { up = 1; break; }
        if (!up) up = keep > 0 ? (x->d[keep - 1] - '0') & 1 : 0; /* tie: to even */
    }
    x->n = keep;
    if (up) {
        int i = keep - 1;
        while (i >= 0 && x->d[i] == '9') x->d[i--] = '0';
        if (i >= 0) x->d[i]++;
        else { x->d[0] = '1'; x->n = 1; x->dp++; }  /* 999.. -> 1000.. */
    }
    if (x->n == 0) { x->d[0] = '0'; x->n = 1; x->dp = 1; }
    while (x->n > 1 && x->d[x->n - 1] == '0') x->n--;
}

static char digit_at(const struct decimal *x, int i) { return i >= 0 && i < x->n ? x->d[i] : '0'; }
static int is_zero(const struct decimal *x) { return x->n == 1 && x->d[0] == '0'; }

struct out { char *p; size_t cap, len; };
static void emit(struct out *o, char c) { if (o->len < o->cap) o->p[o->len] = c; o->len++; }

static void fixed(struct out *o, struct decimal *x, int prec, int alt) {
    round_digits(x, x->dp + prec);
    if (is_zero(x)) x->dp = 1;
    if (x->dp <= 0) emit(o, '0');
    for (int i = 0; i < x->dp; i++) emit(o, digit_at(x, i));
    if (prec > 0 || alt) emit(o, '.');
    for (int i = 0; i < prec; i++) emit(o, digit_at(x, x->dp + i));
}

static void expo(struct out *o, struct decimal *x, int prec, int alt, int upper) {
    round_digits(x, prec + 1);
    int e = is_zero(x) ? 0 : x->dp - 1;
    emit(o, x->d[0]);
    if (prec > 0 || alt) emit(o, '.');
    for (int i = 1; i <= prec; i++) emit(o, digit_at(x, i));
    emit(o, upper ? 'E' : 'e');
    emit(o, e < 0 ? '-' : '+');
    if (e < 0) e = -e;
    char tmp[6];
    int t = 0;
    do { tmp[t++] = (char)('0' + e % 10); e /= 10; } while (e);
    if (t < 2) tmp[t++] = '0';
    while (t) emit(o, tmp[--t]);
}

int __fmt_double(char *buf, size_t cap, double v, char conv, int prec, int flags) {
    struct out o = { buf, cap, 0 };
    int upper = flags & __FMT_UPPER, alt = flags & __FMT_ALT;
    if (__builtin_isnan(v) || __builtin_isinf(v)) {
        const char *s = __builtin_isnan(v) ? (upper ? "NAN" : "nan") : (upper ? "INF" : "inf");
        while (*s) emit(&o, *s++);
        return (int)(o.len < cap ? o.len : cap);
    }
    if (prec > 1000) prec = 1000;
    struct decimal x;
    to_decimal(v, &x);
    if (conv == 'f') fixed(&o, &x, prec, alt);
    else if (conv == 'e') expo(&o, &x, prec, alt, upper);
    else { /* 'g': %e or %f, whichever suits the exponent, then trailing zeros removed */
        int p = prec == 0 ? 1 : prec;
        struct decimal t = x;
        round_digits(&t, p);
        int e = is_zero(&t) ? 0 : t.dp - 1;
        size_t start = o.len;
        if (e < -4 || e >= p) expo(&o, &x, p - 1, alt, upper);
        else fixed(&o, &x, p - 1 - e, alt);
        if (!alt && o.len <= cap) {
            /* strip zeros at the end of the fraction (before any exponent) */
            char *s = buf + start, *end = buf + o.len;
            char *dot = memchr(s, '.', (size_t)(end - s));
            if (dot) {
                char *ep = memchr(s, upper ? 'E' : 'e', (size_t)(end - s));
                char *fe = ep ? ep : end, *q = fe;
                while (q > dot + 1 && q[-1] == '0') q--;
                if (q == dot + 1) q = dot;
                size_t tail = (size_t)(end - fe);
                memmove(q, fe, tail);
                o.len = (size_t)(q - buf) + tail;
            }
        }
    }
    return (int)(o.len < cap ? o.len : cap);
}
#endif
