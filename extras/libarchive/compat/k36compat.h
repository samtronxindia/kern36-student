/* Force-included (gcc -include) into every libarchive, tar and unzip source file, so that the
 * imported files stay unmodified: declarations kern36's own headers do not have. */
#ifndef K36_LA_COMPAT_H
#define K36_LA_COMPAT_H
#include <stddef.h>
#include <stdlib.h>
#include <sys/types.h>

/* kern36's <stdlib.h> says 1 (its only locale is "C"); compat.c converts UTF-8. */
#undef MB_CUR_MAX
#define MB_CUR_MAX 4

int mbtowc(wchar_t *restrict pwc, const char *restrict s, size_t n);
int wctomb(char *s, wchar_t wc);
size_t wcstombs(char *restrict d, const wchar_t *restrict s, size_t n);

/* In kern36's C library, but not declared where libarchive looks (<string.h>, <strings.h>). */
void explicit_bzero(void *p, size_t n);

/* In the kernel, not in the C library. */
int linkat(int fromfd, const char *from, int tofd, const char *to, int flags);
int unlinkat(int dirfd, const char *path, int flags);
ssize_t readlinkat(int dirfd, const char *restrict path, char *restrict buf, size_t n);
#endif
