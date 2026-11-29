/* ln - make links.   ln [-s] [-f] [-v] TARGET [LINK_NAME | DIRECTORY]   ln ... TARGET... DIRECTORY
 * Without -s a hard link (another name for the same inode); with -s a symbolic link
 * holding the TARGET text. -f replaces an existing LINK_NAME. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <err.h>
#include <sys/stat.h>
#include "util.h"

int main(int argc, char **argv) {
    int c, sym = 0, force = 0, verbose = 0, noderef = 0;
    while ((c = getopt(argc, argv, "sfvnT")) != -1) {
        switch (c) {
        case 's': sym = 1; break;
        case 'f': force = 1; break;
        case 'v': verbose = 1; break;
        case 'n': case 'T': noderef = 1; break;
        default: fprintf(stderr, "usage: ln [-sfv] TARGET [LINK_NAME | DIR]\n"); return 1;
        }
    }
    int n = argc - optind;
    if (n < 1) { warnx("missing file operand"); return 1; }
    const char *last = argv[argc - 1];
    struct stat st;
    int last_dir = n >= 2 && (noderef ? lstat(last, &st) : stat(last, &st)) == 0 && S_ISDIR(st.st_mode);
    if (n > 2 && !last_dir) { warnx("target '%s' is not a directory", last); return 1; }
    int ntargets = n == 1 ? 1 : n - 1;
    int status = 0;
    for (int i = 0; i < ntargets; i++) {
        const char *target = argv[optind + i];
        char *tmp = xstrdup(target);
        size_t l = strlen(tmp);
        while (l > 1 && tmp[l - 1] == '/') tmp[--l] = 0;
        const char *base = strrchr(tmp, '/');
        base = base ? base + 1 : tmp;
        char *name = n == 1 ? xstrdup(base) : last_dir ? path_join(last, base) : xstrdup(last);
        free(tmp);
        if (force && lstat(name, &st) == 0 && !S_ISDIR(st.st_mode)) unlink(name);
        int r = sym ? symlink(target, name) : link(target, name);
        if (r < 0) {
            if (sym) warn("failed to create symbolic link '%s'", name);
            else warn("failed to create hard link '%s' => '%s'", name, target);
            status = 1;
        } else if (verbose) {
            printf("'%s' -> '%s'\n", name, target);
        }
        free(name);
    }
    return status;
}
