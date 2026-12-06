/* kern36 glue for musl-regex: the part of <wctype.h> that TRE uses, for the "C" locale of
 * kern36 (one byte = one character; only the ASCII range has classes, as in glibc's and
 * musl's "C" locale). Implemented on top of <ctype.h>. static inline, private to the regex
 * build: see wchar.h in this directory. */
#ifndef K36_MUSL_REGEX_WCTYPE_H
#define K36_MUSL_REGEX_WCTYPE_H
#include <ctype.h>
#include <string.h>
#include "wchar.h"

typedef unsigned long wctype_t;

#define K36_WC_ASCII(c) ((wint_t)(c) < 128)
static inline int iswalnum(wint_t c)  { return K36_WC_ASCII(c) && isalnum((int)c); }
static inline int iswalpha(wint_t c)  { return K36_WC_ASCII(c) && isalpha((int)c); }
static inline int iswblank(wint_t c)  { return K36_WC_ASCII(c) && isblank((int)c); }
static inline int iswcntrl(wint_t c)  { return K36_WC_ASCII(c) && iscntrl((int)c); }
static inline int iswdigit(wint_t c)  { return K36_WC_ASCII(c) && isdigit((int)c); }
static inline int iswgraph(wint_t c)  { return K36_WC_ASCII(c) && isgraph((int)c); }
static inline int iswlower(wint_t c)  { return K36_WC_ASCII(c) && islower((int)c); }
static inline int iswprint(wint_t c)  { return K36_WC_ASCII(c) && isprint((int)c); }
static inline int iswpunct(wint_t c)  { return K36_WC_ASCII(c) && ispunct((int)c); }
static inline int iswspace(wint_t c)  { return K36_WC_ASCII(c) && isspace((int)c); }
static inline int iswupper(wint_t c)  { return K36_WC_ASCII(c) && isupper((int)c); }
static inline int iswxdigit(wint_t c) { return K36_WC_ASCII(c) && isxdigit((int)c); }
static inline wint_t towlower(wint_t c) { return K36_WC_ASCII(c) ? (wint_t)tolower((int)c) : c; }
static inline wint_t towupper(wint_t c) { return K36_WC_ASCII(c) ? (wint_t)toupper((int)c) : c; }

/* wctype("alpha") etc.: 1..12 in the order below, 0 for an unknown class name. */
static inline wctype_t wctype(const char *name)
{
    static const char names[] =
        "alnum\0alpha\0blank\0cntrl\0digit\0graph\0"
        "lower\0print\0punct\0space\0upper\0xdigit\0";
    const char *p = names;
    for (wctype_t i = 1; *p; i++, p += strlen(p) + 1)
        if (!strcmp(name, p))
            return i;
    return 0;
}

static inline int iswctype(wint_t c, wctype_t t)
{
    switch (t) {
    case 1:  return iswalnum(c);
    case 2:  return iswalpha(c);
    case 3:  return iswblank(c);
    case 4:  return iswcntrl(c);
    case 5:  return iswdigit(c);
    case 6:  return iswgraph(c);
    case 7:  return iswlower(c);
    case 8:  return iswprint(c);
    case 9:  return iswpunct(c);
    case 10: return iswspace(c);
    case 11: return iswupper(c);
    case 12: return iswxdigit(c);
    }
    return 0;
}
#endif
