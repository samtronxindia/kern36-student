/* regex.h - a small regular expression engine (lib/regex.c), used by grep.
 *
 * Syntax: POSIX basic (BRE, grep's default) and extended (ERE, grep -E) expressions:
 *   .  [abc]  [^a-z]  [[:alpha:]]  ^  $  *  +  ?  {n,m}  |  ( )  \w \W \s \S \< \> \b
 * In BRE, + ? | ( ) { } are operators only when backslash-escaped (\+ \? \| \( \) \{ \}),
 * as in GNU grep. Back-references (\1) are not supported.
 * Matching is leftmost-longest (POSIX) and runs in time proportional to
 * (text length x pattern size) per start position: no exponential backtracking. */
#ifndef K36_REGEX_H
#define K36_REGEX_H
#include <stddef.h>

#define RE_EXTENDED 1
#define RE_ICASE 2

struct re;
/* Returns NULL on a syntax error, with a message in err. */
struct re *re_compile(const char *pattern, int flags, char *err, size_t errcap);
void re_free(struct re *re);
/* Does s[0..len) contain a match anywhere? */
int re_match_any(const struct re *re, const char *s, size_t len);
/* Find the leftmost-longest match starting at or after `from`. Returns 1 and sets
 * [*ms, *me) or returns 0. */
int re_search(const struct re *re, const char *s, size_t len, size_t from, size_t *ms, size_t *me);
/* All match ends for a match starting exactly at `start`, longest first; returns count. */
int re_match_ends(const struct re *re, const char *s, size_t len, size_t start, size_t *ends, int max);
#endif
