/* kern36 glue for musl-regex: the part of <wchar.h> that TRE (tre.h, regcomp.c, regexec.c)
 * uses. kern36's C library has no wide characters and only the "C" locale, where every
 * byte is one character, so each function here is the single-byte identity mapping
 * (byte b <-> wide character b, 0 <= b <= 255).
 *
 * Everything is static inline: this header is on the include path ONLY while the regex
 * library itself is compiled (see regex.mk), it exports no symbols, and so it cannot clash
 * with a program that brings its own wide-character compat code. Not a public header. */
#ifndef K36_MUSL_REGEX_WCHAR_H
#define K36_MUSL_REGEX_WCHAR_H
#include <stddef.h>
#include <limits.h>

typedef unsigned int wint_t;
typedef struct { unsigned __opaque; } mbstate_t;
#define WEOF ((wint_t)-1)

/* One byte is one character: 0 for the terminating NUL, else 1. */
static inline int mbtowc(wchar_t *restrict pwc, const char *restrict s, size_t n)
{
    if (!s)
        return 0;               /* single-byte encoding: no shift state */
    if (!n)
        return -1;
    if (pwc)
        *pwc = (unsigned char)*s;
    return *s != 0;
}

static inline size_t wcslen(const wchar_t *s)
{
    const wchar_t *p = s;
    while (*p)
        p++;
    return (size_t)(p - s);
}
#endif
