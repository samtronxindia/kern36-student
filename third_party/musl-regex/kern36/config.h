/* kern36 glue for musl-regex: definitions that musl's regex sources take from musl's own
 * headers and that kern36's C library does not have. Force-included (gcc -include) into
 * every upstream file by regex.mk. */
#ifndef K36_MUSL_REGEX_CONFIG_H
#define K36_MUSL_REGEX_CONFIG_H
/* musl src/include/features.h: library-internal symbol. */
#define hidden __attribute__((__visibility__("hidden")))
/* musl include/limits.h (POSIX <limits.h> values; kern36's limits.h lacks them). */
#ifndef RE_DUP_MAX
#define RE_DUP_MAX 255
#endif
#ifndef CHARCLASS_NAME_MAX
#define CHARCLASS_NAME_MAX 14
#endif
#endif
