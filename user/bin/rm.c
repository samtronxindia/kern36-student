/* rm - remove files and directories.   rm [-r|-R] [-f] [-d] [-v] FILE...
 * -r removes directories and their contents, -f ignores missing files and never fails
 * for them, -d removes empty directories. Refuses ".", ".." and "/". */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <dirent.h>
#include <err.h>
#include <sys/stat.h>
#include "util.h"

static int recursive, force, dirs, verbose;

static int remove_tree(const char *path) {
    struct stat st;
    if (lstat(path, &st) < 0) {
        if (force && errno == ENOENT) return 0;
        warn("cannot remove '%s'", path);
        return -1;
    }
    if (!S_ISDIR(st.st_mode)) {
        if (unlink(path) < 0) { warn("cannot remove '%s'", path); return -1; }
        if (verbose) printf("removed '%s'\n", path);
        return 0;
    }
    if (!recursive) {
        if (dirs) {
            if (rmdir(path) < 0) { warn("cannot remove '%s'", path); return -1; }
            if (verbose) printf("removed directory '%s'\n", path);
            return 0;
        }
        errno = EISDIR;
        warn("cannot remove '%s'", path);
        return -1;
    }
    DIR *d = opendir(path);
    if (!d) { warn("cannot remove '%s'", path); return -1; }
    int r = 0;
    /* Collect names first: removing entries while reading a directory can make some
     * filesystems skip entries. */
    char **names = 0;
    size_t n = 0, cap = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (n == cap) { cap = cap ? cap * 2 : 32; names = xrealloc(names, cap * sizeof *names); }
        names[n++] = xstrdup(e->d_name);
    }
    closedir(d);
    for (size_t i = 0; i < n; i++) {
        char *p = path_join(path, names[i]);
        if (remove_tree(p) < 0) r = -1;
        free(p);
        free(names[i]);
    }
    free(names);
    if (rmdir(path) < 0) { if (r == 0) warn("cannot remove '%s'", path); return -1; }
    if (verbose) printf("removed directory '%s'\n", path);
    return r;
}

int main(int argc, char **argv) {
    int c;
    while ((c = getopt(argc, argv, "rRfdiv")) != -1) {
        switch (c) {
        case 'r': case 'R': recursive = 1; break;
        case 'f': force = 1; break;
        case 'd': dirs = 1; break;
        case 'i': break;
        case 'v': verbose = 1; break;
        default: fprintf(stderr, "usage: rm [-rfdv] FILE...\n"); return 1;
        }
    }
    if (optind >= argc) {
        if (force) return 0;
        warnx("missing operand");
        fprintf(stderr, "usage: rm [-rfdv] FILE...\n");
        return 1;
    }
    int status = 0;
    for (int i = optind; i < argc; i++) {
        const char *p = argv[i];
        const char *base = strrchr(p, '/');
        base = base ? base + 1 : p;
        if (!strcmp(base, ".") || !strcmp(base, "..")) {
            warnx("refusing to remove '.' or '..' directory: skipping '%s'", p);
            status = 1;
            continue;
        }
        if (strspn(p, "/") == strlen(p) && *p) {
            warnx("it is dangerous to operate recursively on '/'");
            status = 1;
            continue;
        }
        if (remove_tree(p) < 0) status = 1;
    }
    return status;
}
