/* pmatch.h - the process-matching code shared by pgrep and pkill (extras/pgrep, extras/pkill).
 * Both programs are one source file each plus common/pmatch.c, pulled in through build.mk. */
#ifndef K36_PMATCH_H
#define K36_PMATCH_H

/* Does the small regular expression PAT match NAME? Unanchored search, unless EXACT (the
 * whole name must match). ICASE ignores case. The supported syntax is described in pgrep(1). */
int pm_match(const char *pat, const char *name, int exact, int icase);

/* The whole program. KILL_MODE 0: pgrep, 1: pkill. Returns the exit status. */
int pm_main(int argc, char **argv, int kill_mode);

#endif
