/* math.h - a small from-scratch subset (libc/math.c). Only with floating point enabled. */
#ifndef _MATH_H
#define _MATH_H
#ifdef __K36_NO_FLOAT
#error "math.h needs floating point: build with USER_FPU=1"
#endif
#define HUGE_VAL __builtin_huge_val()
#define INFINITY __builtin_inff()
#define NAN __builtin_nanf("")
/* How errors are reported: through errno (EDOM, ERANGE), not floating-point exception flags. */
#define MATH_ERRNO 1
#define MATH_ERREXCEPT 2
#define math_errhandling MATH_ERRNO
#define M_PI 3.14159265358979323846
#define M_E 2.7182818284590452354
#define isnan(x) __builtin_isnan(x)
#define isinf(x) __builtin_isinf(x)
#define isfinite(x) __builtin_isfinite(x)
#define signbit(x) __builtin_signbit(x)
double fabs(double x);
double floor(double x);
double ceil(double x);
double trunc(double x);
double round(double x);
double fmod(double x, double y);
double sqrt(double x);
double modf(double x, double *ip);
double frexp(double x, int *e);
double ldexp(double x, int e);
double pow(double x, double y);
double exp(double x);
double log(double x);
double log10(double x);
double log2(double x);
double sin(double x);
double cos(double x);
double tan(double x);
double atan(double x);
double atan2(double y, double x);
#endif
