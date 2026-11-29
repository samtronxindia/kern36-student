/* test_fat.c - host tests of kernel/fs/fat/fat_core.c (the /boot FAT32 driver).
 *
 *   test_fat random IMAGE SEED OPS   random operations against an in-memory model, then
 *                                    checks: read back through the driver after a remount,
 *                                    fsck.fat -n clean, and every file and directory as
 *                                    mtools (an independent FAT implementation) sees it
 *   test_fat crash IMAGE             replace a file by rename-over (what pkg does for
 *                                    /boot/kernel.elf), recording every sector write; then
 *                                    for every prefix of those writes (a crash at that
 *                                    moment), check with mtools that kernel.elf is either
 *                                    the complete old or the complete new file
 * IMAGE must be a fresh FAT32 image (mformat -F); the script run.sh makes them. */
#include "fat.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <sys/stat.h>

static int fails, passes;
#define CHECK(c, ...) do { if (c) passes++; else { fails++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- the image as a block device, with an optional write log --------------------------------- */
struct img { int fd; uint64_t sectors; int logging; struct wlog *log; size_t nlog, cap; };
struct wlog { uint64_t lba; uint8_t data[512]; };
static int img_read(void *ctx, uint64_t lba, uint32_t n, void *buf) {
    struct img *m = ctx;
    if (lba + n > m->sectors) return -1;
    return pread(m->fd, buf, (size_t)n * 512, (off_t)(lba * 512)) == (ssize_t)n * 512 ? 0 : -1;
}
static int img_write(void *ctx, uint64_t lba, uint32_t n, const void *buf) {
    struct img *m = ctx;
    if (lba + n > m->sectors) return -1;
    if (m->logging)
        for (uint32_t i = 0; i < n; i++) {
            if (m->nlog == m->cap) { m->cap = m->cap ? m->cap * 2 : 1024; m->log = realloc(m->log, m->cap * sizeof *m->log); }
            m->log[m->nlog].lba = lba + i;
            memcpy(m->log[m->nlog].data, (const uint8_t *)buf + i * 512, 512);
            m->nlog++;
        }
    return pwrite(m->fd, buf, (size_t)n * 512, (off_t)(lba * 512)) == (ssize_t)n * 512 ? 0 : -1;
}
static int img_flush(void *ctx) { return fsync(((struct img *)ctx)->fd) < 0 ? -1 : 0; }

static struct fat_fs *mount_img(struct img *m, const char *path) {
    m->fd = open(path, O_RDWR);
    if (m->fd < 0) { perror(path); exit(2); }
    struct stat st;
    fstat(m->fd, &st);
    m->sectors = (uint64_t)st.st_size / 512;
    struct fat_blockdev d = { m, 512, m->sectors, img_read, img_write, img_flush };
    struct fat_fs *fs;
    int r = fat_mount(&d, 0, &fs);
    if (r < 0) { printf("FAIL: mount %s: %d\n", path, r); exit(1); }
    return fs;
}

static uint64_t fake_now(void) { return 1795347000ull * 1000000000ull; }

/* ---- the model ----------------------------------------------------------------------------- */
#define MAXE 3000
struct ent { int used, dir; char path[400]; uint8_t *data; size_t len; };
static struct ent model[MAXE];

static struct ent *mfind(const char *path) {
    for (int i = 0; i < MAXE; i++) if (model[i].used && !strcasecmp(model[i].path, path)) return &model[i];
    return 0;
}
static struct ent *madd(const char *path, int dir) {
    for (int i = 0; i < MAXE; i++) if (!model[i].used) {
        memset(&model[i], 0, sizeof model[i]);
        model[i].used = 1; model[i].dir = dir;
        snprintf(model[i].path, sizeof model[i].path, "%s", path);
        return &model[i];
    }
    return 0;
}

/* resolve a path ("/a/b") to an inode through the driver */
static int resolve(struct fat_fs *fs, const char *path, uint64_t *ino) {
    uint64_t cur = FAT_ROOT_INO;
    char buf[400];
    snprintf(buf, sizeof buf, "%s", path);
    for (char *save = 0, *c = strtok_r(buf, "/", &save); c; c = strtok_r(0, "/", &save)) {
        int r = fat_lookup(fs, cur, c, &cur);
        if (r < 0) return r;
    }
    *ino = cur;
    return 0;
}
static void split(const char *path, char *dir, char *name) {
    const char *s = strrchr(path, '/');
    snprintf(dir, 400, "%.*s", (int)(s - path), path);
    if (!dir[0]) strcpy(dir, "/");
    snprintf(name, 256, "%s", s + 1);
}

static const char *names[] = {
    "kernel.elf", "KERNEL.OLD", "BOOTX64.EFI", "readme", "A Long File Name With Spaces.txt",
    "Mixed.Case", "x", "very-long-name-that-needs-several-long-name-entries-for-sure-0123456789.data",
    "caf\xc3\xa9.txt", "two.dots.here", "UPPER", "lower.c", "~tilde", "s p a c e", "12345678.123",
    "123456789.12", ".hidden", "e\xe2\x82\xac.bin", "ab", "dir.d",
};
#define NNAMES (sizeof names / sizeof names[0])

static int meq(const void *a, const void *b, size_t n) { return n == 0 || !memcmp(a, b, n); }
static int sh(const char *cmd) { return system(cmd); }

static unsigned rnd(unsigned *s) { *s = *s * 1103515245u + 12345u; return (*s >> 8) & 0xffffff; }

static int run_random(const char *img, unsigned seed, int nops) {
    unsigned seed0 = seed;
    int nospc = 0;
    struct img m;
    memset(&m, 0, sizeof m);
    struct fat_fs *fs = mount_img(&m, img);
    fat_set_clock(fs, fake_now);
    madd("", 1);   /* root */
    model[0].path[0] = 0;
    char dirs[64][400];
    int ndirs = 1;
    strcpy(dirs[0], "");
    for (int op = 0; op < nops; op++) {
        unsigned k = rnd(&seed) % 100;
        const char *base = dirs[rnd(&seed) % ndirs];
        char path[400], dpath[400], nm[256];
        snprintf(path, sizeof path, "%s/%s", base, names[rnd(&seed) % NNAMES]);
        split(path, dpath, nm);
        uint64_t dino, ino;
        if (resolve(fs, dpath[0] ? dpath : "/", &dino) < 0) { printf("FAIL: resolve %s\n", dpath); fails++; continue; }
        struct ent *e = mfind(path);
        if (k < 30) {                                         /* create + write */
            int r;
            if (!e) {
                r = fat_create(fs, dino, nm, &ino);
                if (r == -ENOSPC) { nospc++; continue; }
                CHECK(r == 0, "create %s: %d", path, r);
                if (r) continue;
                e = madd(path, 0);
                if (!e) { printf("model full\n"); exit(2); }
            } else if (e->dir) continue;
            else if ((r = resolve(fs, path, &ino)) < 0) { CHECK(0, "lookup %s: %d", path, r); continue; }
            size_t off = e->len && rnd(&seed) % 3 ? rnd(&seed) % (e->len + 2000) : 0;
            size_t len = rnd(&seed) % 3 == 0 ? rnd(&seed) % 70000 : rnd(&seed) % 3000;
            uint8_t *d = malloc(len + 1);
            for (size_t i = 0; i < len; i++) d[i] = (uint8_t)rnd(&seed);
            int64_t w = fat_write(fs, ino, off, d, len);
            if (w == -ENOSPC) { nospc++; free(d); continue; }   /* nothing changed */
            CHECK(w == (int64_t)len, "write %s off %zu len %zu: %ld", path, off, len, (long)w);
            if (off + len > e->len) { e->data = realloc(e->data, off + len); if (off > e->len) memset(e->data + e->len, 0, off - e->len); e->len = off + len; }
            if (len) memcpy(e->data + off, d, len);
            free(d);
        } else if (k < 40) {                                  /* mkdir */
            if (e || ndirs >= 60) continue;
            int r = fat_mkdir(fs, dino, nm, &ino);
            if (r == -ENOSPC) { nospc++; continue; }
            CHECK(r == 0, "mkdir %s: %d", path, r);
            if (!r) { madd(path, 1); strcpy(dirs[ndirs++], path); }
        } else if (k < 52) {                                  /* unlink / rmdir */
            if (!e) {
                int r = fat_unlink(fs, dino, nm);
                CHECK(r == -ENOENT, "unlink missing %s: %d", path, r);
                continue;
            }
            if (e->dir) {
                int empty = 1;
                size_t pl = strlen(path);
                for (int i = 0; i < MAXE; i++) if (model[i].used && !strncasecmp(model[i].path, path, pl) && model[i].path[pl] == '/') empty = 0;
                int r = fat_rmdir(fs, dino, nm);
                CHECK(r == (empty ? 0 : -ENOTEMPTY), "rmdir %s: %d (empty %d)", path, r, empty);
                if (!r) {
                    e->used = 0;
                    for (int i = 0; i < ndirs; i++) if (!strcasecmp(dirs[i], path)) { memmove(dirs[i], dirs[i + 1], (size_t)(ndirs - i - 1) * 400); ndirs--; break; }
                }
            } else {
                int r = fat_unlink(fs, dino, nm);
                CHECK(r == 0, "unlink %s: %d", path, r);
                free(e->data);
                e->used = 0;
            }
        } else if (k < 64) {                                  /* truncate */
            if (!e || e->dir) continue;
            if (resolve(fs, path, &ino) < 0) continue;
            size_t ns = rnd(&seed) % (e->len + 5000);
            int r = fat_truncate(fs, ino, ns);
            if (r == -ENOSPC) { nospc++; continue; }
            CHECK(r == 0, "truncate %s %zu: %d", path, ns, r);
            e->data = realloc(e->data, ns + 1);
            if (ns > e->len) memset(e->data + e->len, 0, ns - e->len);
            e->len = ns;
        } else if (k < 80) {                                  /* rename */
            if (!e) continue;
            const char *b2 = dirs[rnd(&seed) % ndirs];
            char np[400], nd[400], nn[256];
            snprintf(np, sizeof np, "%s/%s", b2, names[rnd(&seed) % NNAMES]);
            if (e->dir) {
                size_t pl = strlen(path);
                if (!strncasecmp(np, path, pl) && (np[pl] == '/' || !np[pl])) continue;   /* into itself */
            }
            split(np, nd, nn);
            uint64_t ndino;
            if (resolve(fs, nd[0] ? nd : "/", &ndino) < 0) continue;
            struct ent *t = mfind(np);
            int expect = 0;
            if (t && t != e) {
                if (t->dir && !e->dir) expect = -EISDIR;
                else if (!t->dir && e->dir) expect = -ENOTDIR;
                else if (t->dir) {
                    size_t pl = strlen(np);
                    for (int i = 0; i < MAXE; i++) if (model[i].used && !strncasecmp(model[i].path, np, pl) && model[i].path[pl] == '/') expect = -ENOTEMPTY;
                }
            }
            int r = fat_rename(fs, dino, nm, ndino, nn);
            if (r == -ENOSPC) { nospc++; continue; }
            CHECK(r == expect, "rename %s -> %s: %d, expected %d", path, np, r, expect);
            if (r) continue;
            if (t && t != e) {
                free(t->data);
                t->used = 0;
                if (t->dir) for (int i = 0; i < ndirs; i++) if (!strcasecmp(dirs[i], np)) { memmove(dirs[i], dirs[i + 1], (size_t)(ndirs - i - 1) * 400); ndirs--; break; }
            }
            /* rename the entry and, for a directory, everything below it */
            size_t pl = strlen(path);
            char old[400];
            strcpy(old, path);
            for (int i = 0; i < MAXE; i++) {
                if (!model[i].used) continue;
                if (!strcasecmp(model[i].path, old)) strcpy(model[i].path, np);
                else if (!strncasecmp(model[i].path, old, pl) && model[i].path[pl] == '/') {
                    char tmp[400];
                    snprintf(tmp, sizeof tmp, "%s%s", np, model[i].path + pl);
                    strcpy(model[i].path, tmp);
                }
            }
            for (int i = 0; i < ndirs; i++) {
                if (!strcasecmp(dirs[i], old)) strcpy(dirs[i], np);
                else if (!strncasecmp(dirs[i], old, pl) && dirs[i][pl] == '/') {
                    char tmp[400];
                    snprintf(tmp, sizeof tmp, "%s%s", np, dirs[i] + pl);
                    strcpy(dirs[i], tmp);
                }
            }
        } else {                                              /* read back */
            if (!e || e->dir) continue;
            if (resolve(fs, path, &ino) < 0) { CHECK(0, "lookup %s", path); continue; }
            uint8_t *b = malloc(e->len + 10);
            int64_t n = fat_read(fs, ino, 0, b, e->len + 10);
            CHECK(n == (int64_t)e->len && meq(b, e->data, e->len), "read %s: %ld of %zu", path, (long)n, e->len);
            free(b);
        }
    }
    CHECK(fat_unmount(fs) == 0, "unmount");
    close(m.fd);
    /* remount: everything reads back, readdir lists exactly the model */
    fs = mount_img(&m, img);
    int nfiles = 0, ndir = 0;
    for (int i = 1; i < MAXE; i++) {
        if (!model[i].used) continue;
        uint64_t ino;
        int r = resolve(fs, model[i].path, &ino);
        CHECK(r == 0, "after remount: lookup %s: %d", model[i].path, r);
        if (r) continue;
        struct fat_stat st;
        fat_getattr(fs, ino, &st);
        CHECK(st.is_dir == model[i].dir, "type of %s", model[i].path);
        if (model[i].dir) { ndir++; continue; }
        nfiles++;
        uint8_t *b = malloc(model[i].len + 1);
        int64_t n = fat_read(fs, ino, 0, b, model[i].len + 1);
        CHECK(n == (int64_t)model[i].len && meq(b, model[i].data, model[i].len), "after remount: content of %s", model[i].path);
        free(b);
    }
    for (int i = 0; i < MAXE; i++) {
        if (!model[i].used || !model[i].dir) continue;
        uint64_t dino, cookie = 0, ino;
        resolve(fs, model[i].path[0] ? model[i].path : "/", &dino);
        char nm[256];
        int isdir, count = 0, expect = 0;
        while (fat_readdir(fs, dino, &cookie, nm, &ino, &isdir) == 1) {
            if (!strcmp(nm, ".") || !strcmp(nm, "..")) continue;
            char p[700];
            snprintf(p, sizeof p, "%s/%s", model[i].path, nm);
            CHECK(mfind(p) != 0, "readdir lists %s, which should not exist", p);
            count++;
        }
        size_t pl = strlen(model[i].path);
        for (int k = 0; k < MAXE; k++)
            if (model[k].used && k != i && !strncasecmp(model[k].path, model[i].path, pl) && model[k].path[pl] == '/' && !strchr(model[k].path + pl + 1, '/')) expect++;
        CHECK(count == expect, "readdir %s: %d entries, expected %d", model[i].path[0] ? model[i].path : "/", count, expect);
    }
    fat_unmount(fs);
    close(m.fd);
    /* fsck.fat must find nothing to repair */
    char cmd[1200];
    snprintf(cmd, sizeof cmd, "fsck.fat -n '%s' > /tmp/test_fat.fsck 2>&1", img);
    int rc = sh(cmd);
    CHECK(rc == 0, "fsck.fat -n is clean (see /tmp/test_fat.fsck)");
    if (rc) (void)sh("cat /tmp/test_fat.fsck");
    /* mtools sees the same files with the same contents */
    int mt_ok = 0, mt_bad = 0;
    for (int i = 1; i < MAXE; i++) {
        if (!model[i].used || model[i].dir) continue;
        snprintf(cmd, sizeof cmd, "LC_ALL=C.UTF-8 mtype -i '%s' '::%s' > /tmp/test_fat.mtype 2>/dev/null", img, model[i].path);
        int r = sh(cmd);
        int fd = open("/tmp/test_fat.mtype", O_RDONLY);
        uint8_t *b = malloc(model[i].len + 2);
        ssize_t n = fd < 0 ? -1 : read(fd, b, model[i].len + 2);
        close(fd);
        if (r == 0 && n == (ssize_t)model[i].len && meq(b, model[i].data, model[i].len)) mt_ok++;
        else { mt_bad++; if (mt_bad < 5) printf("  mtools disagrees on %s (status %d, %ld bytes, expected %zu)\n", model[i].path, r, (long)n, model[i].len); }
        free(b);
    }
    CHECK(mt_bad == 0, "mtools reads the same contents (%d files ok, %d differ)", mt_ok, mt_bad);
    snprintf(cmd, sizeof cmd, "LC_ALL=C.UTF-8 mdir -/ -b -i '%s' :: 2>/dev/null | wc -l > /tmp/test_fat.mdir", img);
    (void)sh(cmd);
    FILE *f = fopen("/tmp/test_fat.mdir", "r");
    int lines = 0;
    if (f) { if (fscanf(f, "%d", &lines) != 1) lines = -1; fclose(f); }
    CHECK(lines == nfiles + ndir, "mdir lists %d entries, model has %d files + %d directories", lines, nfiles, ndir);
    printf("%s: random FAT test (seed %u, %d ops): %d files, %d dirs, %d out-of-space refusals, %d checks, %d failed\n",
           fails ? "FAIL" : "PASS", seed0, nops, nfiles, ndir, nospc, passes, fails);
    return fails != 0;
}

/* ---- crash consistency of rename-over ----------------------------------------------------------- */
static int run_crash(const char *img) {
    struct img m;
    memset(&m, 0, sizeof m);
    struct fat_fs *fs = mount_img(&m, img);
    size_t oldlen = 300000, newlen = 420000;
    uint8_t *oldd = malloc(oldlen), *newd = malloc(newlen);
    for (size_t i = 0; i < oldlen; i++) oldd[i] = (uint8_t)(i * 7 + 1);
    for (size_t i = 0; i < newlen; i++) newd[i] = (uint8_t)(i * 13 + 5);
    uint64_t ino, tmp;
    fat_create(fs, FAT_ROOT_INO, "kernel.elf", &ino);
    fat_write(fs, ino, 0, oldd, oldlen);
    fat_unmount(fs);
    close(m.fd);
    /* the state before the upgrade */
    char base[600], cmd[1400];
    snprintf(base, sizeof base, "%s.base", img);
    snprintf(cmd, sizeof cmd, "cp '%s' '%s'", img, base);
    (void)sh(cmd);
    fs = mount_img(&m, img);
    m.logging = 1;
    /* what pkg does: stage under a temporary name, then rename over the old file */
    CHECK(fat_create(fs, FAT_ROOT_INO, "kernel.elf.pkg-new", &tmp) == 0, "create the staged file");
    for (size_t off = 0; off < newlen; off += 65536) fat_write(fs, tmp, off, newd + off, newlen - off < 65536 ? newlen - off : 65536);
    fat_sync(fs);
    size_t staged_writes = m.nlog;
    CHECK(fat_rename(fs, FAT_ROOT_INO, "kernel.elf.pkg-new", FAT_ROOT_INO, "kernel.elf") == 0, "rename over kernel.elf");
    fat_unmount(fs);
    m.logging = 0;
    close(m.fd);
    printf("  %zu sector writes (%zu for staging, %zu for the rename and unmount)\n", m.nlog, staged_writes, m.nlog - staged_writes);
    /* every prefix of the write log: a crash right after that write */
    char work[600];
    snprintf(work, sizeof work, "%s.crash", img);
    int bad = 0, olds = 0, news = 0, checked = 0;
    size_t step = m.nlog > 400 ? 1 : 1;
    for (size_t k = 0; k <= m.nlog; k += step) {
        if (k < staged_writes && k % 50 && k + 1 != staged_writes) continue;   /* staging: sample */
        snprintf(cmd, sizeof cmd, "cp '%s' '%s'", base, work);
        (void)sh(cmd);
        int fd = open(work, O_RDWR);
        for (size_t i = 0; i < k; i++) if (pwrite(fd, m.log[i].data, 512, (off_t)(m.log[i].lba * 512)) != 512) bad++;
        close(fd);
        snprintf(cmd, sizeof cmd, "LC_ALL=C.UTF-8 mtype -i '%s' ::/kernel.elf > /tmp/test_fat.k 2>/dev/null", work);
        (void)sh(cmd);
        char *data;
        struct stat st;
        stat("/tmp/test_fat.k", &st);
        size_t n = (size_t)st.st_size;
        data = malloc(n + 1);
        fd = open("/tmp/test_fat.k", O_RDONLY);
        ssize_t got = fd < 0 ? 0 : read(fd, data, n);
        n = got < 0 ? 0 : (size_t)got;
        close(fd);
        int is_old = n == oldlen && !memcmp(data, oldd, oldlen), is_new = n == newlen && !memcmp(data, newd, newlen);
        free(data);
        checked++;
        if (is_old) olds++;
        else if (is_new) news++;
        else { bad++; if (bad < 5) printf("  crash after write %zu: kernel.elf is neither old nor new (%zu bytes)\n", k, n); }
        /* fsck.fat may find lost or cross-linked clusters, but must be able to repair */
        if (k % 7 == 0 || k + 3 > m.nlog) {
            snprintf(cmd, sizeof cmd, "fsck.fat -a '%s' >/dev/null 2>&1; fsck.fat -n '%s' >/dev/null 2>&1", work, work);
            if (sh(cmd) != 0) { bad++; printf("  crash after write %zu: fsck.fat cannot repair the image\n", k); }
        }
    }
    CHECK(bad == 0, "crash at %d points: kernel.elf always complete (old %d times, new %d times)", checked, olds, news);
    CHECK(news > 0 && olds > 0, "both outcomes seen");
    snprintf(cmd, sizeof cmd, "fsck.fat -n '%s' >/dev/null 2>&1", img);
    CHECK(sh(cmd) == 0, "fsck.fat clean after the complete rename");
    unlink(work);
    unlink(base);
    free(m.log); free(oldd); free(newd);
    printf("%s: rename-over crash test: %d checks, %d failed\n", fails ? "FAIL" : "PASS", passes, fails);
    return fails != 0;
}

int main(int argc, char **argv) {
    if (argc == 5 && !strcmp(argv[1], "random")) return run_random(argv[2], (unsigned)atoi(argv[3]), atoi(argv[4]));
    if (argc == 3 && !strcmp(argv[1], "crash")) return run_crash(argv[2]);
    fprintf(stderr, "usage: test_fat random IMAGE SEED OPS | crash IMAGE\n");
    return 2;
}
