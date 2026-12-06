/* kern36 glue for musl-regex: regerror.c includes musl's internal "locale_impl.h" only for
 * LCTRANS_CUR (message translation). kern36 has no message catalogues. */
#ifndef K36_MUSL_REGEX_LOCALE_IMPL_H
#define K36_MUSL_REGEX_LOCALE_IMPL_H
#define LCTRANS_CUR(msg) (msg)
#endif
