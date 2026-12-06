/* kern36 compatibility for FreeBSD sed: the <wchar.h> functions sed uses, for kern36's only
 * locale, "C", where one byte is one character (byte b <-> wide character b). Implemented in
 * ../compat.c. Only sed sees this header; the regex library has its own private copy. */
#ifndef K36_SED_WCHAR_H
#define K36_SED_WCHAR_H
#include <stddef.h>
#include <stdio.h>
#include <limits.h>

typedef unsigned int wint_t;
typedef struct { unsigned __opaque; } mbstate_t;
#define WEOF ((wint_t)-1)

wint_t btowc(int c);
int wctob(wint_t wc);
size_t mbrlen(const char *restrict s, size_t n, mbstate_t *restrict ps);
size_t mbrtowc(wchar_t *restrict pwc, const char *restrict s, size_t n, mbstate_t *restrict ps);
size_t mbsrtowcs(wchar_t *restrict dst, const char **restrict src, size_t len,
                 mbstate_t *restrict ps);
int wcwidth(wchar_t wc);
#endif
