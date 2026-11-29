/* owner.c - the common code of chown and chgrp (libk36util.a). */
#include "owner.h"
#include "acct.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include "util.h"

int owner_parse(const char *spec, int group_only, uid_t *uid, gid_t *gid) {
    *uid = (uid_t)-1;
    *gid = (gid_t)-1;
    char buf[128];
    if (strlen(spec) >= sizeof buf) return -1;
    strcpy(buf, spec);
    if (group_only) return buf[0] && acct_group_id(buf, gid) == 0 ? 0 : -1;
    char *sep = strchr(buf, ':');
    if (!sep) sep = strchr(buf, '.');
    if (sep) *sep++ = 0;
    if (buf[0] && acct_user_id(buf, uid) < 0) return -1;
    if (sep && sep[0] && acct_group_id(sep, gid) < 0) return -1;
    if (!buf[0] && !(sep && sep[0])) return -1;
    return 0;
}

int owner_apply(const char *prog, const char *path, uid_t uid, gid_t gid, int recursive, int nofollow,
                int verbose) {
    struct stat st;
    int rc = 0;
    if ((nofollow ? lstat(path, &st) : stat(path, &st)) < 0) {
        fprintf(stderr, "%s: cannot access '%s': %s\n", prog, path, strerror(errno));
        return 1;
    }
    if ((nofollow ? lchown(path, uid, gid) : chown(path, uid, gid)) < 0) {
        fprintf(stderr, "%s: changing ownership of '%s': %s\n", prog, path, strerror(errno));
        rc = 1;
    } else if (verbose) {
        printf("ownership of '%s' changed\n", path);
    }
    /* -R never follows symbolic links found inside the tree. */
    if (recursive && S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        if (!d) { fprintf(stderr, "%s: cannot read directory '%s': %s\n", prog, path, strerror(errno)); return 1; }
        struct dirent *de;
        while ((de = readdir(d))) {
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
            char *p = path_join(path, de->d_name);
            rc |= owner_apply(prog, p, uid, gid, 1, 1, verbose);
            free(p);
        }
        closedir(d);
    }
    return rc;
}
