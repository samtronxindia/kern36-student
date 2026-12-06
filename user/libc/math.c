/* math.c - a small, from-scratch subset of <math.h> (only with USER_FPU=1).
 * Simple and readable rather than last-bit accurate: range reduction followed by Taylor
 * series, good to about 1e-15 relative error for ordinary arguments. sqrt uses the SSE2
 * instruction.
 *
 * Errors are reported the C way (math_errhandling is MATH_ERRNO): a DOMAIN error (the result
 * is not a real number: log(-1), sqrt(-1), pow(-8, 0.5), fmod(x, 0)) returns NaN and sets
 * errno to EDOM; a POLE or RANGE error (the result is infinite or too large or too small for
 * a double: log(0), pow(0, -1), exp(1000), exp(-1000)) returns +-HUGE_VAL or 0 and sets
 * errno to ERANGE. A NaN argument is not an error: it just gives NaN. errno is never set to
 * 0, so a caller that wants to test it clears it first. */
#ifndef __K36_NO_FLOAT
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

static double domain_error(void) { errno = EDOM; return NAN; }
static double range_error(double result) { errno = ERANGE; return result; }

double fabs(double x) { return x < 0 ? -x : (x == 0 ? 0.0 : x); }

double trunc(double x) {
    if (!(fabs(x) < 4503599627370496.0)) return x; /* >= 2^52, inf, nan: already integral */
    return (double)(long long)x;
}
double floor(double x) { double t = trunc(x); return t > x ? t - 1 : t; }
double ceil(double x) { double t = trunc(x); return t < x ? t + 1 : t; }
double round(double x) { return x < 0 ? -floor(-x + 0.5) : floor(x + 0.5); }
double fmod(double x, double y) {
    if (isnan(x) || isnan(y)) return NAN;
    if (y == 0 || isinf(x)) return domain_error();
    if (isinf(y)) return x;
    double q = trunc(x / y), r = x - q * y;
    /* correct the occasional off-by-one from the rounded quotient */
    if (y > 0 ? (x >= 0 ? r < 0 : r > 0) : (x >= 0 ? r < 0 : r > 0)) r += x >= 0 ? fabs(y) : -fabs(y);
    if (fabs(r) >= fabs(y)) r -= x >= 0 ? fabs(y) : -fabs(y);
    return r;
}
double sqrt(double x) {
    double r;
    if (x < 0) return domain_error();
    __asm__("sqrtsd %1, %0" : "=x"(r) : "x"(x));
    return r;
}
double modf(double x, double *ip) { double t = trunc(x); *ip = t; return x - t; }

double frexp(double x, int *e) {
    if (x == 0 || isinf(x) || isnan(x)) { *e = 0; return x; }
    uint64_t b;
    memcpy(&b, &x, 8);
    int ex = (int)(b >> 52 & 0x7ff);
    if (ex == 0) { x *= 18014398509481984.0; memcpy(&b, &x, 8); ex = (int)(b >> 52 & 0x7ff) - 54; } /* subnormal */
    *e = ex - 1022;
    b = (b & ~(0x7ffull << 52)) | (1022ull << 52);
    memcpy(&x, &b, 8);
    return x;
}
double ldexp(double x, int e) {
    double x0 = x;
    while (e > 1000) { x *= 0x1p1000; e -= 1000; }
    while (e < -1000) { x *= 0x1p-1000; e += 1000; }
    uint64_t b = (uint64_t)(e + 1023) << 52;
    double f;
    memcpy(&f, &b, 8);
    double r = x * f;
    if (isfinite(x0) && x0 != 0 && (isinf(r) || r == 0)) errno = ERANGE;  /* overflow, underflow */
    return r;
}

#define LN2 0.69314718055994530942
double exp(double x) {
    if (isnan(x)) return x;
    if (isinf(x)) return x > 0 ? x : 0;   /* exact results, not errors */
    if (x > 709.8) return range_error(HUGE_VAL);   /* overflow */
    if (x < -745.2) return range_error(0);         /* underflow */
    /* x = k*ln2 + r, |r| <= ln2/2; e^x = 2^k * e^r */
    double k = round(x / LN2), r = x - k * LN2, term = 1, sum = 1;
    for (int i = 1; i < 30; i++) { term *= r / i; sum += term; if (fabs(term) < 1e-17 * sum) break; }
    return ldexp(sum, (int)k);
}
double log(double x) {
    if (isnan(x)) return x;
    if (x < 0) return domain_error();
    if (x == 0) return range_error(-HUGE_VAL);     /* pole */
    if (isinf(x)) return x;
    int e;
    double m = frexp(x, &e);           /* x = m * 2^e, 0.5 <= m < 1 */
    if (m < 0.70710678118654752) { m *= 2; e--; }
    /* log(m) = 2 atanh(s), s = (m-1)/(m+1), |s| < 0.172 */
    double s = (m - 1) / (m + 1), s2 = s * s, term = s, sum = 0;
    for (int i = 1; i < 60; i += 2) { sum += term / i; term *= s2; if (fabs(term) < 1e-18) break; }
    return 2 * sum + e * LN2;
}
double log10(double x) { return log(x) / 2.30258509299404568402; }
double log2(double x) { return log(x) / LN2; }
double pow(double x, double y) {
    if (y == 0) return 1;
    if (isnan(x) || isnan(y)) return NAN;
    if (y == trunc(y) && fabs(y) < 1 << 30) {  /* integer power: exact repeated squaring */
        long long n = (long long)y;
        double r = 1, b = x;
        unsigned long long u = (unsigned long long)(n < 0 ? -n : n);
        while (u) { if (u & 1) r *= b; b *= b; u >>= 1; }
        r = n < 0 ? 1 / r : r;
        /* 0 to a negative power is a pole; a finite base giving infinity is an overflow */
        if (isinf(r) && isfinite(x)) errno = ERANGE;
        return r;
    }
    if (x < 0) return isinf(x) ? (y > 0 ? INFINITY : 0) : domain_error();
    if (x == 0) return y > 0 ? 0 : range_error(HUGE_VAL);
    if (isinf(x)) return y > 0 ? x : 0;
    if (isinf(y)) return (x > 1) == (y > 0) ? (x == 1 ? 1 : INFINITY) : (x == 1 ? 1 : 0);
    return exp(y * log(x));   /* exp reports overflow and underflow */
}

/* sin/cos: reduce to [-pi/4, pi/4] by multiples of pi/2, then a Taylor series. */
static double sin_series(double r) {
    double r2 = r * r, term = r, sum = r;
    for (int i = 1; i < 12; i++) { term *= -r2 / ((2 * i) * (2 * i + 1)); sum += term; }
    return sum;
}
static double cos_series(double r) {
    double r2 = r * r, term = 1, sum = 1;
    for (int i = 1; i < 12; i++) { term *= -r2 / ((2 * i - 1) * (2 * i)); sum += term; }
    return sum;
}
static double reduce(double x, int *quadrant) {
    double k = round(x / (M_PI / 2));
    /* subtract k*pi/2 in two parts to keep precision (Cody-Waite) */
    double r = (x - k * 1.57079632673412561417) - k * 6.07710050650619224932e-11;
    *quadrant = (int)((long long)k & 3);
    return r;
}
double sin(double x) {
    if (isinf(x) || isnan(x)) return NAN;
    int q;
    double r = reduce(x, &q);
    switch (q) { case 0: return sin_series(r); case 1: return cos_series(r);
                 case 2: return -sin_series(r); default: return -cos_series(r); }
}
double cos(double x) {
    if (isinf(x) || isnan(x)) return NAN;
    int q;
    double r = reduce(x, &q);
    switch (q) { case 0: return cos_series(r); case 1: return -sin_series(r);
                 case 2: return -cos_series(r); default: return sin_series(r); }
}
double tan(double x) { return sin(x) / cos(x); }

double atan(double x) {
    if (isnan(x)) return x;
    int neg = x < 0;
    if (neg) x = -x;
    int inv = x > 1;
    if (inv) x = 1 / x;
    /* atan(x) = 2 atan(x / (1 + sqrt(1 + x^2))) brings x below tan(pi/8) */
    double y = x / (1 + sqrt(1 + x * x));
    double y2 = y * y, term = y, sum = 0;
    for (int i = 1; i < 80; i += 2) { sum += term / i; term *= -y2; if (fabs(term) < 1e-18) break; }
    double r = 2 * sum;
    if (inv) r = M_PI / 2 - r;
    return neg ? -r : r;
}
double atan2(double y, double x) {
    if (x > 0) return atan(y / x);
    if (x < 0) return y >= 0 ? atan(y / x) + M_PI : atan(y / x) - M_PI;
    if (y > 0) return M_PI / 2;
    if (y < 0) return -M_PI / 2;
    return 0;
}
#endif
