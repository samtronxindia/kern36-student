/* mkdir - make directories.   mkdir [-p] [-v] [-m MODE] DIR...
 * -p creates missing parents and is quiet if the directory exists. MODE is octal. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <err.h>
#include <sys/stat.h>
#include "util.h"

static int parents, verbose, explicit_mode;

/* final: PATH is a directory named on the command line (not a parent made by -p). It gets
 * exactly the -m MODE: mkdir(2) applies the umask, so chmod it. Existing ones are left alone. */
static int make(const char *path, mode_t mode, int final) {
    if (mkdir(path, mode) == 0) {
        if (final && explicit_mode && chmod(path, mode) < 0) warn("setting mode of '%s'", path);
        if (verbose) printf("mkdir: created directory '%s'\n", path);
        return 0;
    }
    if (parents && errno == EEXIST) {
        struct stat st;
        if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) return 0;
        errno = EEXIST;
    }
    return -1;
}

static int make_parents(const char *path, mode_t mode) {
    char *p = xstrdup(path);
    int r = 0;
    for (char *s = p + 1; *s; s++) {
        if (*s != '/') continue;
        *s = 0;
        if (make(p, 0777, 0) < 0 && errno != EEXIST) { warn("cannot create directory '%s'", p); r = -1; break; }
        *s = '/';
        while (s[1] == '/') s++;
    }
    if (r == 0 && make(p, mode, 1) < 0) { warn("cannot create directory '%s'", path); r = -1; }
    free(p);
    return r;
}

int main(int argc, char **argv) {
    int c;
    mode_t mode = 0777;
    while ((c = getopt(argc, argv, "pvm:")) != -1) {
        switch (c) {
        case 'p': parents = 1; break;
        case 'v': verbose = 1; break;
        case 'm': {
            char *end;
            long m = strtol(optarg, &end, 8);
            if (*end || m < 0 || m > 07777) errx(1, "invalid mode '%s' (only octal modes are supported)", optarg);
            mode = (mode_t)m;
            explicit_mode = 1;
            break;
        }
        default: fprintf(stderr, "usage: mkdir [-pv] [-m MODE] DIR...\n"); return 1;
        }
    }
    if (optind >= argc) { warnx("missing operand"); return 1; }
    int status = 0;
    for (int i = optind; i < argc; i++) {
        if (parents) { if (make_parents(argv[i], mode) < 0) status = 1; }
        else if (make(argv[i], mode, 1) < 0) { warn("cannot create directory '%s'", argv[i]); status = 1; }
    }
    return status;
}
