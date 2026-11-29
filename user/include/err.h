/* err.h - BSD-style error reporting: "prog: message: strerror(errno)" on stderr. */
#ifndef _ERR_H
#define _ERR_H
#include <stdarg.h>
void warn(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void warnx(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
_Noreturn void err(int status, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
_Noreturn void errx(int status, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void vwarn(const char *fmt, va_list ap);
void vwarnx(const char *fmt, va_list ap);
extern const char *__progname; /* basename of argv[0], set by the start-up code */
#endif
