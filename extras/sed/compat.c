/* kern36 compatibility code for FreeBSD sed (third_party/freebsd-sed): the wide-character
 * functions sed calls, for kern36's single "C" locale, in which every byte is one character
 * and wide character b is byte b. Only the ASCII range has character classes (as in the
 * "C" locale of glibc and musl), so bytes 128..255 count as non-printable, and sed's `l'
 * command shows them as octal escapes. Also errc() and getprogname() from BSD. */
#include <ctype.h>
#include <err.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "compat/wchar.h"
#include "compat/wctype.h"

wint_t btowc(int c)
{
    return c == EOF ? WEOF : (wint_t)(unsigned char)c;
}

int wctob(wint_t wc)
{
    return wc <= 255 ? (int)wc : EOF;
}

size_t mbrtowc(wchar_t *restrict pwc, const char *restrict s, size_t n, mbstate_t *restrict ps)
{
    (void)ps;               /* single-byte encoding: no shift state */
    if (!s)
        return 0;
    if (!n)
        return (size_t)-2;  /* incomplete: no byte given */
    if (pwc)
        *pwc = (unsigned char)*s;
    return *s != 0;
}

size_t mbrlen(const char *restrict s, size_t n, mbstate_t *restrict ps)
{
    return mbrtowc(NULL, s, n, ps);
}

size_t mbsrtowcs(wchar_t *restrict dst, const char **restrict src, size_t len,
                 mbstate_t *restrict ps)
{
    const unsigned char *s = (const unsigned char *)*src;
    size_t i;

    (void)ps;
    if (!dst) {             /* only count the characters (= bytes) */
        for (i = 0; s[i]; i++)
            ;
        return i;
    }
    for (i = 0; i < len; i++) {
        dst[i] = s[i];
        if (!s[i]) {
            *src = NULL;    /* converted the terminating NUL */
            return i;
        }
    }
    *src = (const char *)(s + i);
    return i;
}

int iswprint(wint_t wc)
{
    return wc < 128 && isprint((int)wc);
}

int wcwidth(wchar_t wc)
{
    if (wc == 0)
        return 0;
    return iswprint((wint_t)wc) ? 1 : -1;
}

/* BSD <err.h>: like err(), but with the error number given instead of errno. */
void errc(int status, int code, const char *fmt, ...)
{
    va_list ap;

    fprintf(stderr, "%s: ", __progname);
    if (fmt) {
        va_start(ap, fmt);
        vfprintf(stderr, fmt, ap);
        va_end(ap);
        fputs(": ", stderr);
    }
    fprintf(stderr, "%s\n", strerror(code));
    exit(status);
}

/* BSD <stdlib.h> */
const char *getprogname(void)
{
    return __progname;
}
