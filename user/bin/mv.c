/* mv - move (rename) files.   mv [-f] [-n] [-v] SOURCE DEST   mv ... SOURCE... DIRECTORY
 * A rename(2) within one filesystem; across filesystems (EXDEV) the file or tree is
 * copied with "cp -a" semantics and the source removed. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <err.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include "util.h"

static int verbose, no_clobber;

static int run(char *const argv[]) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) { execvp(argv[0], argv); _exit(127); }
    int st;
    if (waitpid(pid, &st, 0) < 0) return -1;
    return WIFEXITED(st) && WEXITSTATUS(st) == 0 ? 0 : -1;
}

static int move(const char *src, const char *dst) {
    struct stat ss, ds;
    if (lstat(src, &ss) < 0) { warn("cannot stat '%s'", src); return -1; }
    if (lstat(dst, &ds) == 0) {
        if (ss.st_dev == ds.st_dev && ss.st_ino == ds.st_ino) {
            warnx("'%s' and '%s' are the same file", src, dst);
            return -1;
        }
        if (no_clobber) return 0;
    }
    if (rename(src, dst) == 0) {
        if (verbose) printf("renamed '%s' -> '%s'\n", src, dst);
        return 0;
    }
    if (errno == EXDEV) {
        char *cp[] = { "cp", "-a", (char *)src, (char *)dst, 0 };
        char *rm[] = { "rm", "-rf", (char *)src, 0 };
        if (run(cp) == 0 && run(rm) == 0) {
            if (verbose) printf("copied '%s' -> '%s'\n", src, dst);
            return 0;
        }
        warnx("cannot move '%s' to '%s' across filesystems", src, dst);
        return -1;
    }
    if (errno == EINVAL) warnx("cannot move '%s' to a subdirectory of itself, '%s'", src, dst);
    else warn("cannot move '%s' to '%s'", src, dst);
    return -1;
}

int main(int argc, char **argv) {
    int c;
    while ((c = getopt(argc, argv, "fivn")) != -1) {
        switch (c) {
        case 'f': case 'i': break;
        case 'v': verbose = 1; break;
        case 'n': no_clobber = 1; break;
        default: fprintf(stderr, "usage: mv [-fvn] SOURCE... DEST\n"); return 1;
        }
    }
    int n = argc - optind;
    if (n < 2) {
        if (n == 0) warnx("missing file operand");
        else warnx("missing destination file operand after '%s'", argv[optind]);
        return 1;
    }
    const char *dest = argv[argc - 1];
    struct stat ds;
    int dest_dir = stat(dest, &ds) == 0 && S_ISDIR(ds.st_mode);
    if (n > 2 && !dest_dir) { warnx("target '%s' is not a directory", dest); return 1; }
    int status = 0;
    for (int i = optind; i < argc - 1; i++) {
        char *target;
        if (dest_dir) {
            char *tmp = xstrdup(argv[i]);
            size_t l = strlen(tmp);
            while (l > 1 && tmp[l - 1] == '/') tmp[--l] = 0;
            const char *base = strrchr(tmp, '/');
            target = path_join(dest, base ? base + 1 : tmp);
            free(tmp);
        } else {
            target = xstrdup(dest);
        }
        if (move(argv[i], target) < 0) status = 1;
        free(target);
    }
    return status;
}
