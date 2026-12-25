/* What libarchive, tar and unzip need and kern36's C library does not have.
 *
 * Wide characters: conversions are strict UTF-8 (no overlong forms, no surrogates, nothing
 * above U+10FFFF), whatever setlocale says. kern36 passes file names through as bytes, so
 * names in archives (UTF-8 today) come out the same on disk. The conversions keep no state
 * between calls: an incomplete character is reported as such and not remembered; libarchive
 * always passes whole strings. */
#include <errno.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "compat/k36compat.h"
#include "compat/wchar.h"
#include "compat/wctype.h"
#include "compat/langinfo.h"

size_t mbrtowc(wchar_t *restrict pwc, const char *restrict s, size_t n, mbstate_t *restrict ps)
{
    const unsigned char *p = (const unsigned char *)s;
    unsigned c, min;
    size_t len;

    (void)ps;
    if (!s)
        return 0;
    if (!n)
        return (size_t)-2;
    c = p[0];
    if (c < 0x80) {
        if (pwc)
            *pwc = (wchar_t)c;
        return c != 0;
    }
    if (c >= 0xc2 && c <= 0xdf)      { len = 2; c &= 0x1f; min = 0x80; }
    else if (c >= 0xe0 && c <= 0xef) { len = 3; c &= 0x0f; min = 0x800; }
    else if (c >= 0xf0 && c <= 0xf4) { len = 4; c &= 0x07; min = 0x10000; }
    else goto bad;
    for (size_t i = 1; i < len; i++) {
        if (i >= n)
            return (size_t)-2;
        if ((p[i] & 0xc0) != 0x80)
            goto bad;
        c = c << 6 | (p[i] & 0x3f);
    }
    if (c < min || c > 0x10ffff || (c >= 0xd800 && c <= 0xdfff))
        goto bad;
    if (pwc)
        *pwc = (wchar_t)c;
    return len;
bad:
    errno = EILSEQ;
    return (size_t)-1;
}

size_t wcrtomb(char *restrict s, wchar_t wc, mbstate_t *restrict ps)
{
    unsigned c = (unsigned)wc;

    (void)ps;
    if (!s)
        return 1;
    if (c < 0x80) {
        s[0] = (char)c;
        return 1;
    }
    if (c < 0x800) {
        s[0] = (char)(0xc0 | c >> 6);
        s[1] = (char)(0x80 | (c & 0x3f));
        return 2;
    }
    if (c > 0x10ffff || (c >= 0xd800 && c <= 0xdfff)) {
        errno = EILSEQ;
        return (size_t)-1;
    }
    if (c < 0x10000) {
        s[0] = (char)(0xe0 | c >> 12);
        s[1] = (char)(0x80 | (c >> 6 & 0x3f));
        s[2] = (char)(0x80 | (c & 0x3f));
        return 3;
    }
    s[0] = (char)(0xf0 | c >> 18);
    s[1] = (char)(0x80 | (c >> 12 & 0x3f));
    s[2] = (char)(0x80 | (c >> 6 & 0x3f));
    s[3] = (char)(0x80 | (c & 0x3f));
    return 4;
}

int mbtowc(wchar_t *restrict pwc, const char *restrict s, size_t n)
{
    size_t r = mbrtowc(pwc, s, n, NULL);

    if (r == (size_t)-2)
        errno = EILSEQ;
    return r >= (size_t)-2 ? -1 : (int)r;
}

int wctomb(char *s, wchar_t wc)
{
    return s ? (int)wcrtomb(s, wc, NULL) : 0;
}

size_t wcstombs(char *restrict d, const wchar_t *restrict s, size_t n)
{
    size_t used = 0;

    for (;; s++) {
        char b[4];
        size_t r = wcrtomb(b, *s, NULL);

        if (r == (size_t)-1)
            return r;
        if (d) {
            if (used + r > n)
                return used;
            memcpy(d + used, b, r);
        }
        if (!*s)
            return used;        /* the final 0 is written but not counted */
        used += r;
    }
}

size_t wcslen(const wchar_t *s)
{
    size_t n = 0;

    while (s[n])
        n++;
    return n;
}

int wcsncmp(const wchar_t *a, const wchar_t *b, size_t n)
{
    for (; n; n--, a++, b++) {
        if (*a != *b)
            return *a < *b ? -1 : 1;
        if (!*a)
            break;
    }
    return 0;
}

int wcscmp(const wchar_t *a, const wchar_t *b)
{
    return wcsncmp(a, b, (size_t)-1);
}

int wcscoll(const wchar_t *a, const wchar_t *b)
{
    return wcscmp(a, b);
}

int wmemcmp(const wchar_t *a, const wchar_t *b, size_t n)
{
    for (; n; n--, a++, b++)
        if (*a != *b)
            return *a < *b ? -1 : 1;
    return 0;
}

wchar_t *wmemcpy(wchar_t *restrict d, const wchar_t *restrict s, size_t n)
{
    return memcpy(d, s, n * sizeof *d);
}

wchar_t *wmemmove(wchar_t *d, const wchar_t *s, size_t n)
{
    return memmove(d, s, n * sizeof *d);
}

wchar_t *wcscpy(wchar_t *restrict d, const wchar_t *restrict s)
{
    return wmemcpy(d, s, wcslen(s) + 1);
}

wchar_t *wcsncpy(wchar_t *restrict d, const wchar_t *restrict s, size_t n)
{
    size_t i = 0;

    for (; i < n && s[i]; i++)
        d[i] = s[i];
    for (; i < n; i++)
        d[i] = 0;
    return d;
}

wchar_t *wcschr(const wchar_t *s, wchar_t c)
{
    for (; *s != c; s++)
        if (!*s)
            return NULL;
    return (wchar_t *)s;
}

wchar_t *wcsrchr(const wchar_t *s, wchar_t c)
{
    const wchar_t *last = NULL;

    do {
        if (*s == c)
            last = s;
    } while (*s++);
    return (wchar_t *)last;
}

/* Everything except control characters (C0, DEL, C1) can be shown as it is. */
int iswprint(wint_t wc)
{
    return (wc >= 0x20 && wc < 0x7f) || (wc >= 0xa0 && wc <= 0x10ffff);
}

wint_t towlower(wint_t wc)
{
    return wc >= 'A' && wc <= 'Z' ? wc + ('a' - 'A') : wc;
}

char *nl_langinfo(nl_item item)
{
    static char codeset[] = "UTF-8", none[] = "";

    return item == CODESET ? codeset : none;
}

int linkat(int fromfd, const char *from, int tofd, const char *to, int flags)
{
    return (int)syscall(SYS_linkat, fromfd, from, tofd, to, flags);
}

int unlinkat(int dirfd, const char *path, int flags)
{
    return (int)syscall(SYS_unlinkat, dirfd, path, flags);
}

ssize_t readlinkat(int dirfd, const char *restrict path, char *restrict buf, size_t n)
{
    return syscall(SYS_readlinkat, dirfd, path, buf, n);
}
