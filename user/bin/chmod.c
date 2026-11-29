/* chmod - change file mode bits.   chmod [-R] [-v] MODE FILE...
 * MODE is octal (755) or symbolic: [ugoa]*[+-=][rwxXst]*, comma-separated (u+x,go-w). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <err.h>
#include <sys/stat.h>
#include "util.h"

static int recursive, verbose;
static const char *spec;

/* Apply the mode specification to an old mode; -1 if the specification is invalid. */
static long apply(const char *s, mode_t old, int isdir) {
    if (*s >= '0' && *s <= '7') {
        char *end;
        long m = strtol(s, &end, 8);
        if (*end || m > 07777) return -1;
        return m;
    }
    mode_t m = old & 07777;
    mode_t um = umask(0);
    umask(um);
    while (*s) {
        mode_t who = 0;
        for (; strchr("ugoa", *s) && *s; s++)
            who |= *s == 'u' ? 04700 : *s == 'g' ? 02070 : *s == 'o' ? 01007 : 07777;
        int implicit = who == 0;
        if (implicit) who = 07777;
        if (!*s || !strchr("+-=", *s)) return -1;
        while (*s && strchr("+-=", *s)) {
            char op = *s++;
            mode_t bits = 0;
            for (; *s && strchr("rwxXst", *s); s++) {
                switch (*s) {
                case 'r': bits |= 0444; break;
                case 'w': bits |= 0222; break;
                case 'x': bits |= 0111; break;
                case 'X': if (isdir || (old & 0111)) bits |= 0111; break;
                case 's': bits |= 06000; break;
                case 't': bits |= 01000; break;
                }
            }
            bits &= who;
            if (implicit) bits &= ~um;      /* "+x" without who respects the umask */
            if (op == '+') m |= bits;
            else if (op == '-') m &= ~bits;
            else m = (m & ~(who & 07777)) | bits;
        }
        if (*s == ',') s++;
        else if (*s) return -1;
    }
    return m;
}

static int change(const char *path) {
    struct stat st;
    if (lstat(path, &st) < 0) { warn("cannot access '%s'", path); return -1; }
    if (S_ISLNK(st.st_mode)) {
        if (recursive) return 0;   /* links themselves have no mode; not followed with -R */
        if (stat(path, &st) < 0) { warn("cannot access '%s'", path); return -1; }
    }
    long m = apply(spec, st.st_mode, S_ISDIR(st.st_mode));
    if (m < 0) errx(1, "invalid mode: '%s'", spec);
    int r = 0;
    if (chmod(path, (mode_t)m) < 0) { warn("changing permissions of '%s'", path); r = -1; }
    else if (verbose) printf("mode of '%s' changed to %04lo\n", path, m);
    if (recursive && S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        if (!d) { warn("cannot read directory '%s'", path); return -1; }
        struct dirent *e;
        while ((e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            char *p = path_join(path, e->d_name);
            if (change(p) < 0) r = -1;
            free(p);
        }
        closedir(d);
    }
    return r;
}

int main(int argc, char **argv) {
    int i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1] && !strchr("rwxXst", argv[i][1]); i++) {
        if (!strcmp(argv[i], "--")) { i++; break; }
        for (const char *o = argv[i] + 1; *o; o++) {
            if (*o == 'R') recursive = 1;
            else if (*o == 'v') verbose = 1;
            else { fprintf(stderr, "usage: chmod [-Rv] MODE FILE...\n"); return 1; }
        }
    }
    if (argc - i < 2) { fprintf(stderr, "usage: chmod [-Rv] MODE FILE...\n"); return 1; }
    spec = argv[i++];
    if (apply(spec, 0644, 0) < 0) errx(1, "invalid mode: '%s'", spec);
    int status = 0;
    for (; i < argc; i++) if (change(argv[i]) < 0) status = 1;
    return status;
}
