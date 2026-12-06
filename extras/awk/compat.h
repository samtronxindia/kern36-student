/* compat.h - what the one true awk needs and kern36's C library does not have.
 *
 * Force-included into every awk source file (awk_CFLAGS in build.mk: -include awk/compat.h),
 * so the imported files in third_party/onetrue-awk stay unmodified. The functions are in
 * compat.c; <wctype.h> and <fenv.h> are in extras/awk/include/. */
#ifndef K36_AWK_COMPAT_H
#define K36_AWK_COMPAT_H

#include <stddef.h>
#include <stdio.h>
#include <locale.h>
#include <math.h>
#include <signal.h>

/* <locale.h>: kern36 has only the "C" locale, and no LC_NUMERIC category. setlocale accepts
 * any category and always gives "C". */
#ifndef LC_NUMERIC
#define LC_NUMERIC 1
#endif

/* <signal.h>: si_code values for SIGFPE (the Linux numbers). */
#ifndef FPE_INTDIV
#define FPE_INTDIV 1
#define FPE_INTOVF 2
#define FPE_FLTDIV 3
#define FPE_FLTOVF 4
#define FPE_FLTUND 5
#define FPE_FLTRES 6
#define FPE_FLTINV 7
#define FPE_FLTSUB 8
#endif

/* <stdlib.h>: multibyte conversion. MB_CUR_MAX is 1 ("C" locale), so awk never takes the
 * multibyte path; these are single-byte versions for the link. */
typedef unsigned int wint_t;
int mbtowc(wchar_t *restrict wc, const char *restrict s, size_t n);
int wctomb(char *s, wchar_t wc);

/* <stdio.h>: pipes to and from commands, through /bin/sh -c. */
FILE *popen(const char *cmd, const char *mode);
int pclose(FILE *f);

/* <math.h>: kern36's exp/log/pow return inf or nan for out-of-range or out-of-domain
 * arguments without raising the floating-point exception or setting errno, so awk's
 * "argument out of domain" / "result out of range" warnings (math.c) would never fire.
 * These wrappers set errno like a full C library does. */
double k36awk_exp(double x);
double k36awk_log(double x);
double k36awk_pow(double x, double y);
#define exp k36awk_exp
#define log k36awk_log
#define pow k36awk_pow

#endif
