/* <regex.h> for kern36 programs: POSIX regular expressions (regcomp, regexec, regerror,
 * regfree) from musl's TRE-based implementation in third_party/musl-regex/.
 *
 * kern36's own C library has no regex. A program in extras/ that wants one adds this
 * directory to its include path and links the library; see third_party/musl-regex/regex.mk
 * and README.kern36. Basic (BRE) and extended (ERE) syntax, back-references (\1..\9) in
 * both, REG_ICASE, REG_NEWLINE, REG_NOSUB; the "C" locale only (one byte = one character).
 *
 * The declarations and constants are musl's include/regex.h; regex_t has musl's layout
 * (regcomp.c stores its state in __opaque). REG_STARTEND (a BSD/glibc extension, not in
 * musl) is added by kern36's wrapper in kern36/regexec_startend.c. */
#ifndef _REGEX_H
#define _REGEX_H

#include <stddef.h>

typedef long regoff_t;          /* musl: _Addr */

typedef struct re_pattern_buffer {
    size_t re_nsub;
    void *__opaque, *__padding[4];
    size_t __nsub2;
    char __padding2;
} regex_t;

typedef struct {
    regoff_t rm_so;
    regoff_t rm_eo;
} regmatch_t;

/* regcomp() cflags */
#define REG_EXTENDED    1
#define REG_ICASE       2
#define REG_NEWLINE     4
#define REG_NOSUB       8

/* regexec() eflags */
#define REG_NOTBOL      1
#define REG_NOTEOL      2
/* kern36 extension, as in FreeBSD and glibc: match only string[pmatch[0].rm_so ..
 * pmatch[0].rm_eo) (which need not end with a NUL); offsets returned are still relative to
 * string. The substring is treated as a whole subject: '^' matches at its start unless
 * REG_NOTBOL is also given, and nothing before rm_so is seen (no look-behind for \< or \b).
 * kern36 limits: string[rm_eo] must be readable (when it is a NUL the match runs in place,
 * otherwise on a copy of the range), and a NUL inside the range ends the subject there. */
#define REG_STARTEND    4

/* error codes */
#define REG_OK          0
#define REG_NOMATCH     1
#define REG_BADPAT      2
#define REG_ECOLLATE    3
#define REG_ECTYPE      4
#define REG_EESCAPE     5
#define REG_ESUBREG     6
#define REG_EBRACK      7
#define REG_EPAREN      8
#define REG_EBRACE      9
#define REG_BADBR       10
#define REG_ERANGE      11
#define REG_ESPACE      12
#define REG_BADRPT      13

#define REG_ENOSYS      -1

int regcomp(regex_t *__restrict preg, const char *__restrict pattern, int cflags);
int regexec(const regex_t *__restrict preg, const char *__restrict string, size_t nmatch,
            regmatch_t *__restrict pmatch, int eflags);
void regfree(regex_t *preg);
size_t regerror(int errcode, const regex_t *__restrict preg, char *__restrict buf, size_t size);

#endif
