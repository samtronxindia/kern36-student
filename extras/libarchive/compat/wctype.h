/* <wctype.h> for libarchive, tar and unzip on kern36 (../compat.c). */
#ifndef K36_LA_WCTYPE_H
#define K36_LA_WCTYPE_H
#include <wchar.h>
int iswprint(wint_t wc);
wint_t towlower(wint_t wc);
#endif
