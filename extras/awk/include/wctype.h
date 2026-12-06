/* wctype.h for the awk package only (kern36's C library has none): "C" locale, so wide
 * characters are bytes. */
#ifndef K36_AWK_WCTYPE_H
#define K36_AWK_WCTYPE_H
#include <ctype.h>
#ifndef WEOF
#define WEOF ((wint_t)-1)
#endif
static inline wint_t towupper(wint_t c) { return c < 256 ? (wint_t)toupper((int)c) : c; }
static inline wint_t towlower(wint_t c) { return c < 256 ? (wint_t)tolower((int)c) : c; }
#endif
