/* cp - copy files and directories.
 *   cp [-r|-R] [-p] [-f] [-v] [-n] SOURCE DEST      cp ... SOURCE... DIRECTORY
 * -r copies directories recursively (symbolic links inside are copied as links), -p keeps
 * mode and modification time, -n never overwrites, -v names each copy. Data is copied in
 * 64 KiB chunks. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <limits.h>
#include <err.h>
#include <sys/stat.h>
#include "util.h"

static int recursive, preserve, verbose, no_clobber;

static void keep_attrs(const char *dst, const struct stat *st) {
    if (!preserve) return;
    struct timespec t[2] = { st->st_atim, st->st_mtim };
    if (utimensat(AT_FDCWD, dst, t, AT_SYMLINK_NOFOLLOW) < 0 && errno != ENOSYS)
        warn("preserving times for '%s'", dst);
    if (!S_ISLNK(st->st_mode) && chmod(dst, st->st_mode & 07777) < 0) warn("preserving permissions for '%s'", dst);
}

static int copy_file(const char *src, const char *dst, const struct stat *st) {
    int in = open(src, O_RDONLY | O_CLOEXEC);
    if (in < 0) { warn("cannot open '%s' for reading", src); return -1; }
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, st->st_mode & 0777);
    if (out < 0) {
        warn("cannot create regular file '%s'", dst);
        close(in);
        return -1;
    }
    int which = 0;
    int r = copy_fd(in, out, &which);
    if (r < 0) warn(which ? "error writing '%s'" : "error reading '%s'", which ? dst : src);
    close(in);
    if (close(out) < 0 && r == 0) { warn("error writing '%s'", dst); r = -1; }
    if (r == 0) keep_attrs(dst, st);
    return r;
}

static int copy_any(const char *src, const char *dst, int top);

static int copy_dir(const char *src, const char *dst, const struct stat *st) {
    struct stat ds;
    if (stat(dst, &ds) == 0) {
        if (!S_ISDIR(ds.st_mode)) {
            warnx("cannot overwrite non-directory '%s' with directory '%s'", dst, src);
            return -1;
        }
    } else if (mkdir(dst, (st->st_mode & 0777) | 0700) < 0) {
        warn("cannot create directory '%s'", dst);
        return -1;
    }
    DIR *d = opendir(src);
    if (!d) { warn("cannot access '%s'", src); return -1; }
    int r = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char *s = path_join(src, e->d_name), *t = path_join(dst, e->d_name);
        if (copy_any(s, t, 0) < 0) r = -1;
        free(s);
        free(t);
    }
    closedir(d);
    if (chmod(dst, st->st_mode & 07777) < 0) warn("setting permissions for '%s'", dst);
    keep_attrs(dst, st);
    return r;
}

/* The absolute path dst would have (dst itself need not exist yet). */
static int abs_target(const char *dst, char *out) {
    if (realpath(dst, out)) return 0;
    char parent[PATH_MAX];
    snprintf(parent, sizeof parent, "%s", dst);
    size_t l = strlen(parent);
    while (l > 1 && parent[l - 1] == '/') parent[--l] = 0;
    char *slash = strrchr(parent, '/');
    const char *base;
    if (!slash) { base = dst; strcpy(parent, "."); }
    else { base = dst + (slash - parent) + 1; if (slash == parent) slash[1] = 0; else *slash = 0; }
    char rp[PATH_MAX];
    if (!realpath(parent, rp)) return -1;
    snprintf(out, PATH_MAX, "%s/%s", strcmp(rp, "/") ? rp : "", base);
    return 0;
}

static int copy_any(const char *src, const char *dst, int top) {
    struct stat st, ds;
    (void)top;
    /* with -r, symbolic links are copied as links (like GNU cp -R); otherwise followed */
    int r = recursive ? lstat(src, &st) : stat(src, &st);
    if (r < 0) { warn("cannot stat '%s'", src); return -1; }
    int dst_exists = stat(dst, &ds) == 0;
    if (dst_exists && ds.st_dev == st.st_dev && ds.st_ino == st.st_ino) {
        warnx("'%s' and '%s' are the same file", src, dst);
        return -1;
    }
    if (dst_exists && no_clobber && !S_ISDIR(st.st_mode)) return 0;
    if (S_ISDIR(st.st_mode)) {
        if (!recursive) { warnx("-r not specified; omitting directory '%s'", src); return -1; }
        char rs[PATH_MAX], rd[PATH_MAX];
        if (top && realpath(src, rs) && abs_target(dst, rd) == 0) {
            size_t l = strlen(rs);
            if (!strncmp(rs, rd, l) && (rd[l] == '/' || rd[l] == 0)) {
                warnx("cannot copy a directory, '%s', into itself, '%s'", src, dst);
                return -1;
            }
        }
        if (verbose) printf("'%s' -> '%s'\n", src, dst);
        return copy_dir(src, dst, &st);
    }
    if (verbose) printf("'%s' -> '%s'\n", src, dst);
    if (S_ISLNK(st.st_mode)) {
        char buf[PATH_MAX];
        ssize_t n = readlink(src, buf, sizeof buf - 1);
        if (n < 0) { warn("cannot read link '%s'", src); return -1; }
        buf[n] = 0;
        if (dst_exists || lstat(dst, &ds) == 0) unlink(dst);
        if (symlink(buf, dst) < 0) { warn("cannot create symbolic link '%s'", dst); return -1; }
        return 0;
    }
    if (!S_ISREG(st.st_mode)) {
        warnx("'%s': not a regular file (special files are not copied)", src);
        return -1;
    }
    return copy_file(src, dst, &st);
}

int main(int argc, char **argv) {
    int c;
    while ((c = getopt(argc, argv, "rRpfvna")) != -1) {
        switch (c) {
        case 'r': case 'R': recursive = 1; break;
        case 'p': preserve = 1; break;
        case 'a': recursive = 1; preserve = 1; break;
        case 'f': break;
        case 'v': verbose = 1; break;
        case 'n': no_clobber = 1; break;
        default: fprintf(stderr, "usage: cp [-rpfvn] SOURCE... DEST\n"); return 1;
        }
    }
    int n = argc - optind;
    if (n < 2) {
        if (n == 0) warnx("missing file operand");
        else warnx("missing destination file operand after '%s'", argv[optind]);
        fprintf(stderr, "usage: cp [-rpfvn] SOURCE... DEST\n");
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
        if (copy_any(argv[i], target, 1) < 0) status = 1;
        free(target);
    }
    return status;
}
