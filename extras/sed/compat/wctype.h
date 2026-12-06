/* kern36 compatibility for FreeBSD sed: the <wctype.h> function sed uses ("C" locale).
 * Implemented in ../compat.c. */
#ifndef K36_SED_WCTYPE_H
#define K36_SED_WCTYPE_H
#include "wchar.h"
int iswprint(wint_t wc);
#endif
