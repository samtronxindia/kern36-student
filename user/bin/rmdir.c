/* rmdir - remove empty directories.   rmdir [-p] [-v] DIR...
 * -p also removes each parent named in the path, as long as it becomes empty. */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <err.h>
#include "util.h"

int main(int argc, char **argv) {
    int c, parents = 0, verbose = 0;
    while ((c = getopt(argc, argv, "pv")) != -1) {
        if (c == 'p') parents = 1;
        else if (c == 'v') verbose = 1;
        else { fprintf(stderr, "usage: rmdir [-pv] DIR...\n"); return 1; }
    }
    if (optind >= argc) { warnx("missing operand"); return 1; }
    int status = 0;
    for (int i = optind; i < argc; i++) {
        char *p = xstrdup(argv[i]);
        for (;;) {
            size_t l = strlen(p);
            while (l > 1 && p[l - 1] == '/') p[--l] = 0;
            if (rmdir(p) < 0) { warn("failed to remove '%s'", p); status = 1; break; }
            if (verbose) printf("rmdir: removing directory, '%s'\n", p);
            if (!parents) break;
            char *s = strrchr(p, '/');
            if (!s || s == p) break;
            *s = 0;
        }
        free(p);
    }
    return status;
}
