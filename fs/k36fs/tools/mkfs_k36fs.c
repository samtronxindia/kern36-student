/* mkfs.k36fs - create a K36FS volume in an image file (or a region of one), optionally
 * populated from a host directory tree. Usage:
 *   mkfs.k36fs [-L label] [-j journal_blocks] [-N inodes] [-g ag_blocks] [-d rootdir]
 *              [-o ownermap] [-q] [-v] IMAGE[@offset:size]
 * Files are copied in through the normal library API (so the result is exactly what the
 * kernel would have produced). Hard links inside rootdir are preserved.
 *
 * Ownership (milestone 4): everything copied from rootdir is owned by root (0:0) whoever
 * owns the host files, and keeps the host file's permission bits (including set-user-ID,
 * set-group-ID and sticky). An OWNERSHIP MAP then adjusts individual paths. It is the file
 * given with -o, or else ROOTDIR/.k36fs-owners if it exists (that file is not copied into
 * the image). One line per path, '#' starts a comment:
 *     PATH  UID  GID  [MODE]
 * PATH is absolute inside the image; a PATH ending in "/..." applies to the directory and
 * everything below it. UID/GID are numbers; MODE is octal (e.g. 0600, 4755) or "-" to keep
 * the copied mode. Lines are applied in order, so later lines win; a PATH that is not in
 * the image is skipped (counted; listed with -v). Example:
 *     /home/student/...  1000 1000
 *     /etc/shadow        0    0    0600 */
#define _GNU_SOURCE
#include "imgdev.h"
#include "k36fs.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define OWNERS_NAME ".k36fs-owners"
/* Permission bits taken from the build tree never include write permission for group or
 * others: those depend on the builder's umask (002 on Ubuntu gives /etc mode 775, which sudo
 * and pkg refuse to trust). A path that needs them (/tmp) says so in the ownership map. */
#define HOSTMODE(m) ((m) & 07777 & ~022)
static int quiet;
static unsigned long nfiles, ndirs, nlinks, nsyms;
static unsigned long long nbytes;

struct hl { dev_t dev; ino_t ino; kfs_ino_t nino; };
static struct hl *hls;
static size_t nhl, caphl;

static int fail(const char *what, const char *path, int e) {
    fprintf(stderr, "mkfs.k36fs: %s %s: %s\n", what, path, kfs_strerror(e));
    return -1;
}

static int copy_file(struct kfs_fs *fs, kfs_ino_t dir, const char *name, const char *hpath,
                     const struct stat *st) {
    for (size_t i = 0; i < nhl; i++) {
        if (hls[i].dev == st->st_dev && hls[i].ino == st->st_ino) {
            int e = kfs_link(fs, dir, name, hls[i].nino);
            if (e < 0) return fail("link", hpath, e);
            nlinks++;
            return 0;
        }
    }
    kfs_ino_t ino;
    int e = kfs_create(fs, dir, name, HOSTMODE(st->st_mode), &ino);
    if (e < 0) return fail("create", hpath, e);
    int fd = open(hpath, O_RDONLY);
    if (fd < 0) { fprintf(stderr, "mkfs.k36fs: %s: %s\n", hpath, strerror(errno)); return -1; }
    static char buf[1 << 20];
    uint64_t off = 0;
    for (;;) {
        ssize_t n = read(fd, buf, sizeof buf);
        if (n < 0) { close(fd); fprintf(stderr, "mkfs.k36fs: %s: %s\n", hpath, strerror(errno)); return -1; }
        if (n == 0) break;
        /* keep holes: skip all-zero 4 KiB blocks */
        for (ssize_t k = 0; k < n; k += 4096) {
            ssize_t c = n - k < 4096 ? n - k : 4096;
            int zero = 1;
            for (ssize_t z = 0; z < c && zero; z++) if (buf[k + z]) zero = 0;
            if (zero && c == 4096) continue;
            int64_t w = kfs_write(fs, ino, off + (uint64_t)k, buf + k, (size_t)c);
            if (w != c) { close(fd); return fail("write", hpath, w < 0 ? (int)w : KFS_ENOSPC); }
        }
        off += (uint64_t)n;
    }
    close(fd);
    if ((e = kfs_truncate(fs, ino, off)) < 0) return fail("truncate", hpath, e);
    nbytes += off;
    nfiles++;
    if (st->st_nlink > 1) {
        if (nhl == caphl) { caphl = caphl ? caphl * 2 : 64; hls = realloc(hls, caphl * sizeof *hls); }
        hls[nhl++] = (struct hl){ st->st_dev, st->st_ino, ino };
    }
    return 0;
}

/* Host-side recursion is fine (this is a host tool, the depth is that of the source tree). */
static int copy_tree(struct kfs_fs *fs, kfs_ino_t dir, const char *hdir) {
    DIR *d = opendir(hdir);
    if (!d) { fprintf(stderr, "mkfs.k36fs: %s: %s\n", hdir, strerror(errno)); return -1; }
    struct dirent *de;
    int r = 0;
    while (r == 0 && (de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if (dir == KFS_ROOT_INO && !strcmp(de->d_name, OWNERS_NAME)) continue;  /* the map */
        char p[4096];
        snprintf(p, sizeof p, "%s/%s", hdir, de->d_name);
        struct stat st;
        if (lstat(p, &st) < 0) { fprintf(stderr, "mkfs.k36fs: %s: %s\n", p, strerror(errno)); r = -1; break; }
        if (S_ISDIR(st.st_mode)) {
            kfs_ino_t sub;
            int e = kfs_mkdir(fs, dir, de->d_name, HOSTMODE(st.st_mode), &sub);
            if (e < 0) { r = fail("mkdir", p, e); break; }
            ndirs++;
            r = copy_tree(fs, sub, p);
        } else if (S_ISREG(st.st_mode)) {
            r = copy_file(fs, dir, de->d_name, p, &st);
        } else if (S_ISLNK(st.st_mode)) {
            char t[4097];
            ssize_t n = readlink(p, t, sizeof t - 1);
            if (n < 0) { r = -1; break; }
            t[n] = 0;
            int e = kfs_symlink(fs, dir, de->d_name, t, NULL);
            if (e < 0) { r = fail("symlink", p, e); break; }
            nsyms++;
        } else if (!quiet) {
            fprintf(stderr, "mkfs.k36fs: skipping special file %s\n", p);
        }
    }
    closedir(d);
    return r;
}

/* ---- ownership map ---------------------------------------------------------------------- */

static unsigned long nowned, nmissing;
static int verbose;

static int lookup_path(struct kfs_fs *fs, const char *path, kfs_ino_t *out) {
    char buf[4096];
    snprintf(buf, sizeof buf, "%s", path);
    kfs_ino_t cur = KFS_ROOT_INO;
    char *save, *c;
    for (c = strtok_r(buf, "/", &save); c; c = strtok_r(0, "/", &save)) {
        int e = kfs_lookup(fs, cur, c, &cur);
        if (e < 0) return e;
    }
    *out = cur;
    return 0;
}

static int set_owner(struct kfs_fs *fs, kfs_ino_t ino, uint32_t uid, uint32_t gid, long mode) {
    int e = kfs_chown(fs, ino, uid, gid);
    if (e == 0 && mode >= 0) e = kfs_chmod(fs, ino, (uint32_t)mode);
    if (e == 0) nowned++;
    return e;
}

static int set_owner_tree(struct kfs_fs *fs, kfs_ino_t dir, uint32_t uid, uint32_t gid, long mode,
                          int depth) {
    int e = set_owner(fs, dir, uid, gid, mode);
    if (e < 0 || depth > 64) return e;
    struct kfs_stat st;
    if ((e = kfs_stat(fs, dir, &st)) < 0) return e;
    if ((st.mode & KFS_S_IFMT) != KFS_S_IFDIR) return 0;
    uint64_t cookie = 0;
    struct kfs_dirent de;
    while ((e = kfs_readdir(fs, dir, &cookie, &de)) == 1) {
        if (!strcmp(de.name, ".") || !strcmp(de.name, "..")) continue;
        if ((e = set_owner_tree(fs, de.ino, uid, gid, mode, depth + 1)) < 0) return e;
    }
    return e;
}

static int apply_owner_map(struct kfs_fs *fs, const char *mapfile) {
    FILE *f = fopen(mapfile, "r");
    if (!f) { fprintf(stderr, "mkfs.k36fs: %s: %s\n", mapfile, strerror(errno)); return -1; }
    char line[4096];
    int lineno = 0, r = 0;
    while (r == 0 && fgets(line, sizeof line, f)) {
        lineno++;
        char *hash = strchr(line, '#');
        if (hash) *hash = 0;
        char path[4096], ms[32] = "-";
        unsigned long uid, gid;
        int n = sscanf(line, "%4095s %lu %lu %31s", path, &uid, &gid, ms);
        if (n <= 0) continue;
        if (n < 3 || path[0] != '/' || uid > 0xFFFFFFFEul || gid > 0xFFFFFFFEul) {
            fprintf(stderr, "mkfs.k36fs: %s:%d: expected 'PATH UID GID [MODE]'\n", mapfile, lineno);
            r = -1;
            break;
        }
        long mode = -1;
        if (strcmp(ms, "-")) {
            char *end;
            mode = strtol(ms, &end, 8);
            if (*end || mode < 0 || mode > 07777) {
                fprintf(stderr, "mkfs.k36fs: %s:%d: bad mode '%s'\n", mapfile, lineno, ms);
                r = -1;
                break;
            }
        }
        size_t len = strlen(path);
        int recursive = len >= 4 && !strcmp(path + len - 4, "/...");
        if (recursive) path[len - 4 > 0 ? len - 4 : 1] = 0;
        if (!path[0]) strcpy(path, "/");
        kfs_ino_t ino;
        int e = lookup_path(fs, path, &ino);
        if (e == KFS_ENOENT) {
            /* Not an error: one map serves images with and without some programs. */
            nmissing++;
            if (verbose) fprintf(stderr, "mkfs.k36fs: %s:%d: %s not in the image, skipped\n", mapfile, lineno, path);
            continue;
        }
        if (e < 0) {
            fprintf(stderr, "mkfs.k36fs: %s:%d: %s: %s\n", mapfile, lineno, path, kfs_strerror(e));
            r = -1;
            break;
        }
        e = recursive ? set_owner_tree(fs, ino, (uint32_t)uid, (uint32_t)gid, mode, 0)
                      : set_owner(fs, ino, (uint32_t)uid, (uint32_t)gid, mode);
        if (e < 0) r = fail("chown", path, e);
    }
    fclose(f);
    return r;
}

static void usage(void) {
    fprintf(stderr, "usage: mkfs.k36fs [-L label] [-j journal_blocks] [-N inodes] [-g ag_blocks] "
                    "[-d rootdir] [-o ownermap] [-q] [-v] IMAGE[@offset:size]\n");
    exit(2);
}

int main(int argc, char **argv) {
    struct kfs_format_opts o = {0};
    struct kfs_format_ext x = {0};
    const char *root = NULL, *map = NULL;
    int c;
    while ((c = getopt(argc, argv, "L:j:N:g:d:o:qv")) != -1) {
        switch (c) {
        case 'L': o.label = optarg; break;
        case 'j': o.journal_blocks = (uint32_t)strtoul(optarg, 0, 0); break;
        case 'N': o.inode_count = strtoull(optarg, 0, 0); break;
        case 'g': x.ag_blocks = (uint32_t)strtoul(optarg, 0, 0); break;
        case 'd': root = optarg; break;
        case 'o': map = optarg; break;
        case 'q': quiet = 1; break;
        case 'v': verbose = 1; break;
        default: usage();
        }
    }
    if (optind != argc - 1) usage();
    struct imgdev d;
    if (imgdev_open(&d, argv[optind], 0) < 0) return 1;
    o.now_ns = host_now_ns();
    int e = kfs_format_ex(&d.bd, &o, &x);
    if (e < 0) { fprintf(stderr, "mkfs.k36fs: format failed: %s\n", kfs_strerror(e)); return 1; }
    struct kfs_fs *fs;
    if ((e = kfs_mount(&d.bd, 0, &fs)) < 0) { fprintf(stderr, "mkfs.k36fs: mount: %s\n", kfs_strerror(e)); return 1; }
    kfs_set_clock(fs, host_now_ns);
    int r = 0;
    kfs_set_creds(fs, 0, 0);                /* everything copied is root-owned */
    if (root) r = copy_tree(fs, KFS_ROOT_INO, root);
    char mapbuf[4096];
    if (!map && root) {
        snprintf(mapbuf, sizeof mapbuf, "%s/%s", root, OWNERS_NAME);
        if (access(mapbuf, F_OK) == 0) map = mapbuf;
    }
    if (r == 0 && map) r = apply_owner_map(fs, map);
    struct kfs_statfs sf;
    kfs_statfs(fs, &sf);
    e = kfs_unmount(fs);
    if (e < 0) { fprintf(stderr, "mkfs.k36fs: unmount: %s\n", kfs_strerror(e)); r = -1; }
    imgdev_close(&d);
    if (!quiet) {
        printf("k36fs: %s: %llu blocks (%llu MiB), %llu inodes, journal %u blocks, label '%s'\n",
               argv[optind], (unsigned long long)sf.total_blocks, (unsigned long long)(sf.total_blocks >> 8),
               (unsigned long long)sf.total_inodes, sf.journal_blocks, sf.label);
        if (root)
            printf("k36fs: copied %lu files (%llu bytes), %lu dirs, %lu symlinks, %lu hard links from %s\n",
                   nfiles, nbytes, ndirs, nsyms, nlinks, root);
        if (map) printf("k36fs: ownership map %s: %lu inodes changed, %lu paths not in the image\n", map,
                        nowned, nmissing);
        printf("k36fs: %llu blocks free\n", (unsigned long long)sf.free_blocks);
    }
    return r < 0 ? 1 : 0;
}
