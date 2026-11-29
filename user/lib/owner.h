/* owner.h - shared code of chown and chgrp. */
#ifndef K36_OWNER_H
#define K36_OWNER_H
#include <sys/types.h>
/* "USER", "USER:GROUP", ":GROUP", "USER:" (names or numbers); group_only: "GROUP".
 * Unspecified ids are (uid_t)-1. 0 or -1. */
int owner_parse(const char *spec, int group_only, uid_t *uid, gid_t *gid);
/* chown one path (recursively). Prints errors; returns 0 or 1. */
int owner_apply(const char *prog, const char *path, uid_t uid, gid_t gid, int recursive, int nofollow,
                int verbose);
#endif
