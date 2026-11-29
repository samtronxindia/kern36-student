/* groupadd - create a group (root only).   groupadd [-g GID] NAME
 * New gids start at 1000 (after the highest one in use below 60000). */
#include <grp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "acct.h"

int main(int argc, char **argv) {
    const char *gids = NULL;
    int c;
    while ((c = getopt(argc, argv, "g:")) != -1) {
        if (c == 'g') gids = optarg;
        else { fprintf(stderr, "usage: groupadd [-g GID] NAME\n"); return 2; }
    }
    if (optind != argc - 1) { fprintf(stderr, "usage: groupadd [-g GID] NAME\n"); return 2; }
    const char *name = argv[optind];
    if (geteuid() != 0) { fprintf(stderr, "groupadd: only root may add groups\n"); return 1; }
    if (!acct_valid_name(name)) { fprintf(stderr, "groupadd: invalid group name '%s'\n", name); return 1; }
    if (acct_lock("groupadd") < 0) return 1;
    acct_block_signals(1);
    int r = 1;
    gid_t gid = 1000;
    if (getgrnam(name)) { fprintf(stderr, "groupadd: group '%s' already exists\n", name); goto out; }
    if (gids) {
        if (acct_group_id(gids, &gid) < 0 || getgrnam(gids)) { fprintf(stderr, "groupadd: bad gid '%s'\n", gids); goto out; }
        if (getgrgid(gid)) { fprintf(stderr, "groupadd: gid %u is in use\n", (unsigned)gid); goto out; }
    } else {
        struct group *g;
        setgrent();
        while ((g = getgrent())) if (g->gr_gid >= gid && g->gr_gid < 60000) gid = g->gr_gid + 1;
        endgrent();
    }
    size_t len;
    char *old = acct_read(ACCT_GROUP, &len);
    if (!old) { fprintf(stderr, "groupadd: cannot read %s\n", ACCT_GROUP); goto out; }
    struct sbuf b = { 0 };
    sb_add(&b, old, len);
    if (len && old[len - 1] != '\n') sb_str(&b, "\n");
    sb_fmt(&b, "%s:x:%u:\n", name, (unsigned)gid);
    if (b.oom || acct_replace(ACCT_GROUP, b.s, b.n, 0644, 0, 0) < 0) {
        fprintf(stderr, "groupadd: cannot write %s\n", ACCT_GROUP);
        goto out;
    }
    acct_log("groupadd: new group %s gid %u\n", name, (unsigned)gid);
    r = 0;
out:
    acct_unlock();
    acct_block_signals(0);
    return r;
}
