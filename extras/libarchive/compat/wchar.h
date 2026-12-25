/* <wchar.h> for libarchive, tar and unzip on kern36: the functions they use, in UTF-8.
 * kern36 itself treats file names as plain bytes; the consoles show UTF-8. Implemented in
 * ../compat.c. */
#ifndef K36_LA_WCHAR_H
#define K36_LA_WCHAR_H
#include <stddef.h>

typedef unsigned int wint_t;
typedef struct { unsigned __opaque; } mbstate_t;   /* never holds state: see compat.c */
#define WEOF ((wint_t)-1)

size_t mbrtowc(wchar_t *restrict pwc, const char *restrict s, size_t n, mbstate_t *restrict ps);
size_t wcrtomb(char *restrict s, wchar_t wc, mbstate_t *restrict ps);
size_t wcslen(const wchar_t *s);
int wcscmp(const wchar_t *a, const wchar_t *b);
int wcsncmp(const wchar_t *a, const wchar_t *b, size_t n);
int wcscoll(const wchar_t *a, const wchar_t *b);
wchar_t *wcscpy(wchar_t *restrict d, const wchar_t *restrict s);
wchar_t *wcsncpy(wchar_t *restrict d, const wchar_t *restrict s, size_t n);
wchar_t *wcschr(const wchar_t *s, wchar_t c);
wchar_t *wcsrchr(const wchar_t *s, wchar_t c);
int wmemcmp(const wchar_t *a, const wchar_t *b, size_t n);
wchar_t *wmemcpy(wchar_t *restrict d, const wchar_t *restrict s, size_t n);
wchar_t *wmemmove(wchar_t *d, const wchar_t *s, size_t n);
#endif
