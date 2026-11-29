/* chown - change the owner (and group) of files.
 *   chown [-R] [-h] [-v] OWNER[:GROUP] | :GROUP FILE...
 * Names or numeric ids. Only root may give a file to another user; the owner of a file may
 * change its group to one of the groups the owner is in (EPERM otherwise). -h changes a
 * symbolic link itself; -R recurses (never following symbolic links inside the tree).
 * Changing the owner clears the set-user-ID bit (and set-group-ID with group x) of a file. */
#include <stdio.h>
#include <unistd.h>
#include "owner.h"

int main(int argc, char **argv) {
    int R = 0, h = 0, v = 0, c;
    while ((c = getopt(argc, argv, "Rhv")) != -1) {
        if (c == 'R') R = 1;
        else if (c == 'h') h = 1;
        else if (c == 'v') v = 1;
        else goto usage;
    }
    if (argc - optind < 2) goto usage;
    uid_t uid;
    gid_t gid;
    if (owner_parse(argv[optind], 0, &uid, &gid) < 0) {
        fprintf(stderr, "chown: invalid owner: '%s'\n", argv[optind]);
        return 1;
    }
    int rc = 0;
    for (int i = optind + 1; i < argc; i++) rc |= owner_apply("chown", argv[i], uid, gid, R, h, v);
    return rc;
usage:
    fprintf(stderr, "usage: chown [-R] [-h] [-v] OWNER[:GROUP] FILE...\n");
    return 1;
}
