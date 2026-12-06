/* kern36 compat: a small <glob.h> (see compat.c). Only what make needs: patterns with
 * * ? [..] in any path component, GLOB_NOSORT; no tilde, no braces, no GLOB_APPEND. */
#ifndef _GLOB_H
#define _GLOB_H
#include <stddef.h>
typedef struct {
    size_t gl_pathc;
    char **gl_pathv;
    size_t gl_offs;
} glob_t;
#define GLOB_ERR      0x01
#define GLOB_NOSORT   0x20
#define GLOB_NOSPACE  1
#define GLOB_ABORTED  2
#define GLOB_NOMATCH  3
int glob(const char *pattern, int flags, int (*errfunc)(const char *, int), glob_t *g);
void globfree(glob_t *g);
#endif
