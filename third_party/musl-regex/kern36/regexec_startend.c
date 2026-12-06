/* kern36 glue for musl-regex: regexec() with the REG_STARTEND extension.
 *
 * musl's regexec() (src/regexec.c) is compiled with -Dregexec=__k36_musl_regexec (see
 * regex.mk), so the regexec() programs call is this wrapper. Without REG_STARTEND it simply
 * forwards. With REG_STARTEND (FreeBSD/glibc), the subject is string[pmatch[0].rm_so ..
 * pmatch[0].rm_eo): musl only knows NUL-terminated subjects, so we hand it string + rm_so
 * when string[rm_eo] is a NUL (the common case, e.g. sed's pattern space), else a
 * NUL-terminated copy of the substring, and shift the offsets back. So string[rm_eo] must
 * be readable (documented in include/regex.h). */
#include <regex.h>
#include <stdlib.h>
#include <string.h>

int __k36_musl_regexec(const regex_t *restrict preg, const char *restrict string,
                       size_t nmatch, regmatch_t *restrict pmatch, int eflags);

int regexec(const regex_t *restrict preg, const char *restrict string, size_t nmatch,
            regmatch_t *restrict pmatch, int eflags)
{
    if (!(eflags & REG_STARTEND))
        return __k36_musl_regexec(preg, string, nmatch, pmatch, eflags);

    regoff_t so = pmatch[0].rm_so, eo = pmatch[0].rm_eo;
    if (so < 0 || eo < so)
        return REG_BADPAT;          /* what FreeBSD's regexec returns for a bad range */
    eflags &= ~REG_STARTEND;

    const char *subject = string + so;
    char *copy = NULL;
    /* Checking only string[eo] (and not scanning the range for a NUL) keeps a loop over
     * the matches of one long line, like sed's s///g, linear instead of quadratic. */
    if (string[eo] != '\0') {
        copy = malloc((size_t)(eo - so) + 1);
        if (!copy)
            return REG_ESPACE;
        memcpy(copy, subject, (size_t)(eo - so));
        copy[eo - so] = '\0';
        subject = copy;
    }
    /* (A NUL inside the range simply ends the subject early, as it would for musl.) */

    for (size_t i = 0; i < nmatch; i++)
        pmatch[i].rm_so = pmatch[i].rm_eo = -1;
    int r = __k36_musl_regexec(preg, subject, nmatch, pmatch, eflags);
    free(copy);
    if (r == 0 && nmatch) {
        if (pmatch[0].rm_so < 0) {
            /* REG_NOSUB: musl filled nothing; give the caller back its range. */
            pmatch[0].rm_so = so;
            pmatch[0].rm_eo = eo;
        } else {
            for (size_t i = 0; i < nmatch; i++)
                if (pmatch[i].rm_so >= 0) {
                    pmatch[i].rm_so += so;
                    pmatch[i].rm_eo += so;
                }
        }
    }
    return r;
}
