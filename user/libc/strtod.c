/* strtod.c - decimal and hexadecimal text to double (only with USER_FPU=1).
 * Up to 19 significant decimal digits are collected exactly in a 64-bit integer; the
 * value is then scaled by a power of ten in 80-bit long double arithmetic and rounded
 * once to double. That is exact for typical inputs (up to 19 digits and modest exponents)
 * and within one unit in the last place otherwise; it is not the full correctly-rounded
 * algorithm of glibc. */
#include <stdlib.h>
#include <ctype.h>
#include <errno.h>
#include <string.h>
#include <float.h>

#ifndef __K36_NO_FLOAT
static long double pow10l_int(int e) {
    long double r = 1.0L, b = 10.0L;
    unsigned n = (unsigned)(e < 0 ? -e : e);
    while (n) { if (n & 1) r *= b; b *= b; n >>= 1; }
    return e < 0 ? 1.0L / r : r;
}

static int match_ci(const char *s, const char *word) {
    size_t i = 0;
    for (; word[i]; i++) if (tolower((unsigned char)s[i]) != word[i]) return 0;
    return (int)i;
}

long double strtold(const char *restrict s, char **restrict end) {
    const char *p = s;
    while (isspace((unsigned char)*p)) p++;
    int neg = 0;
    if (*p == '+' || *p == '-') neg = *p++ == '-';
    int n;
    if ((n = match_ci(p, "inf"))) {
        p += n;
        if ((n = match_ci(p, "inity"))) p += n;
        if (end) *end = (char *)p;
        return neg ? -__builtin_infl() : __builtin_infl();
    }
    if ((n = match_ci(p, "nan"))) {
        p += n;
        if (*p == '(') { const char *q = strchr(p, ')'); if (q) p = q + 1; }
        if (end) *end = (char *)p;
        return __builtin_nanl("");
    }
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X') && (isxdigit((unsigned char)p[2]) ||
                                                       (p[2] == '.' && isxdigit((unsigned char)p[3])))) {
        /* hexadecimal: 0x1.8p3 */
        p += 2;
        unsigned long long m = 0;
        int ex = 0, any = 0, dot = 0;
        for (;; p++) {
            if (*p == '.' && !dot) { dot = 1; continue; }
            if (!isxdigit((unsigned char)*p)) break;
            int d = isdigit((unsigned char)*p) ? *p - '0' : tolower((unsigned char)*p) - 'a' + 10;
            any = 1;
            if (m >> 60) { if (!dot) ex += 4; continue; }
            m = m * 16 + (unsigned)d;
            if (dot) ex -= 4;
        }
        if ((*p == 'p' || *p == 'P') && (isdigit((unsigned char)p[1]) ||
            ((p[1] == '-' || p[1] == '+') && isdigit((unsigned char)p[2])))) {
            p++;
            int en = 0, eneg = 0;
            if (*p == '+' || *p == '-') eneg = *p++ == '-';
            while (isdigit((unsigned char)*p)) { if (en < 100000) en = en * 10 + (*p - '0'); p++; }
            ex += eneg ? -en : en;
        }
        (void)any;
        if (end) *end = (char *)p;
        long double v = (long double)m;
        while (ex > 0) { v *= 2; ex--; }
        while (ex < 0) { v /= 2; ex++; }
        return neg ? -v : v;
    }
    unsigned long long mant = 0;
    int digits = 0, dexp = 0, any = 0, dot = 0;
    for (;; p++) {
        if (*p == '.' && !dot) { dot = 1; continue; }
        if (!isdigit((unsigned char)*p)) break;
        any = 1;
        if (digits < 19) {
            if (mant || *p != '0') { mant = mant * 10 + (unsigned)(*p - '0'); digits++; }
            if (dot) dexp--;
        } else if (!dot) {
            dexp++;          /* digits beyond 19 only scale the value */
        }
    }
    if (!any) { if (end) *end = (char *)s; return 0; }
    if ((*p == 'e' || *p == 'E') && (isdigit((unsigned char)p[1]) ||
        ((p[1] == '-' || p[1] == '+') && isdigit((unsigned char)p[2])))) {
        p++;
        int en = 0, eneg = 0;
        if (*p == '+' || *p == '-') eneg = *p++ == '-';
        while (isdigit((unsigned char)*p)) { if (en < 100000) en = en * 10 + (*p - '0'); p++; }
        dexp += eneg ? -en : en;
    }
    if (end) *end = (char *)p;
    long double v = (long double)mant;
    if (mant && dexp) {
        if (dexp < -4950) v = 0;
        else if (dexp > 4950) v = __builtin_infl();
        else if (dexp < -4900) v = v * pow10l_int(dexp + 100) * pow10l_int(-100);
        else v *= pow10l_int(dexp);
    }
    return neg ? -v : v;
}

double strtod(const char *restrict s, char **restrict end) {
    long double v = strtold(s, end);
    double d = (double)v;
    if (__builtin_isinf(d) && !__builtin_isinf(v)) errno = ERANGE;
    else if (d == 0 && v != 0) errno = ERANGE;
    return d;
}
float strtof(const char *restrict s, char **restrict end) { return (float)strtod(s, end); }
double atof(const char *s) { return strtod(s, 0); }
#endif
