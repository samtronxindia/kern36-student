/* Functional tests of every K36FS API call, including error cases, large/sparse files,
 * multi-level extent trees, big directories, deep trees, rename edge cases, ENOSPC,
 * read-only mounts, I/O errors, the backup superblock and remount persistence. Every test
 * ends with fsck. */
#include "memdev.h"
#include "kfs_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures, checks;
static int full = 1;
#define T(cond) do { checks++; if (!(cond)) { failures++; printf("    FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)
#define EQ(a, b) do { long long _a = (long long)(a), _b = (long long)(b); checks++; if (_a != _b) { failures++; \
    printf("    FAIL %s:%d: %s = %lld (%s), expected %lld\n", __FILE__, __LINE__, #a, _a, \
           _a < 0 && _a > -200 ? kfs_strerror((int)_a) : "", _b); } } while (0)

static void rep(void *c, const char *m) { (void)c; printf("      fsck: %s\n", m); }
static int fsck(struct memdev *m) { return kfs_fsck(&m->bd, 0, rep, 0); }

static uint64_t fake_time = 1700000000000000000ull;
static uint64_t clk(void) { return fake_time += 1000; }

static uint64_t want_inodes;   /* 0 = default density */
static struct kfs_fs *fresh(struct memdev *m, uint64_t blocks, uint32_t agb) {
    memdev_init(m, blocks);
    struct kfs_format_opts o = { .label = "test", .now_ns = 42, .inode_count = want_inodes };
    struct kfs_format_ext x = { .ag_blocks = agb };
    EQ(kfs_format_ex(&m->bd, &o, &x), 0);
    struct kfs_fs *fs = NULL;
    EQ(kfs_mount(&m->bd, 0, &fs), 0);
    kfs_set_clock(fs, clk);
    return fs;
}

static void done(struct memdev *m, struct kfs_fs *fs) {
    EQ(kfs_unmount(fs), 0);
    EQ(fsck(m), 0);
    memdev_free(m);
}

static uint8_t pat(uint64_t seed, uint64_t off) { return (uint8_t)(seed * 13 + off * 7 + (off >> 12)); }
static void fillp(uint8_t *b, uint64_t seed, uint64_t off, size_t n) { for (size_t i = 0; i < n; i++) b[i] = pat(seed, off + i); }
static int checkp(const uint8_t *b, uint64_t seed, uint64_t off, size_t n) {
    for (size_t i = 0; i < n; i++) if (b[i] != pat(seed, off + i)) return 0;
    return 1;
}

static uint32_t tree_depth(struct kfs_fs *fs, kfs_ino_t ino) {
    struct kfs_iref ir;
    if (kfs_iget(fs, ino, &ir) < 0) return 99;
    uint32_t d = ((struct kfs_xhdr *)ir.di->data)->depth;
    kfs_iput(fs, &ir);
    return d;
}

/* ------------------------------------------------------------------------------------- */

static void test_format_probe(void) {
    printf("  format, probe, statfs, mount options\n");
    struct memdev m;
    memdev_init(&m, 4096);
    EQ(kfs_probe(&m.bd), KFS_EBADFS);
    struct kfs_fs *fs;
    EQ(kfs_mount(&m.bd, 0, &fs), KFS_EBADFS);
    struct memdev tiny;
    memdev_init(&tiny, 500);
    EQ(kfs_format(&tiny.bd, NULL), KFS_EINVAL);
    memdev_free(&tiny);
    uint8_t uuid[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    struct kfs_format_opts o = { .label = "a-label-that-is-longer-than-31-characters", .uuid = uuid, .now_ns = 5,
                                 .journal_blocks = 300, .inode_count = 1000 };
    EQ(kfs_format(&m.bd, &o), 0);
    EQ(kfs_probe(&m.bd), 0);
    EQ(kfs_mount(&m.bd, 0, &fs), 0);
    struct kfs_statfs sf;
    EQ(kfs_statfs(fs, &sf), 0);
    EQ(sf.total_blocks, 4096);
    EQ(sf.journal_blocks, 300);
    T(sf.total_inodes >= 1000);
    EQ(strlen(sf.label), 31);
    T(!memcmp(sf.uuid, uuid, 16));
    EQ(sf.version, KFS_VERSION);
    struct kfs_stat st;
    EQ(kfs_stat(fs, KFS_ROOT_INO, &st), 0);
    EQ(st.mode & KFS_S_IFMT, KFS_S_IFDIR);
    EQ(st.nlink, 2);
    EQ(st.crtime_ns, 5);
    EQ(kfs_stat(fs, 0, &st), KFS_ENOENT);
    EQ(kfs_stat(fs, 999999999, &st), KFS_ENOENT);
    EQ(kfs_stat(fs, 2, &st), KFS_ENOENT);
    EQ(kfs_unmount(fs), 0);
    EQ(fsck(&m), 0);
    /* read-only mount refuses changes */
    EQ(kfs_mount(&m.bd, KFS_MOUNT_RDONLY, &fs), 0);
    kfs_ino_t x;
    EQ(kfs_create(fs, 1, "x", 0644, &x), KFS_EROFS);
    EQ(kfs_mkdir(fs, 1, "x", 0644, &x), KFS_EROFS);
    EQ(kfs_write(fs, 1, 0, "x", 1), KFS_EROFS);
    EQ(kfs_sync(fs), 0);
    uint64_t before = m.writes;
    EQ(kfs_unmount(fs), 0);
    EQ(m.writes, before);
    memdev_free(&m);
}

static void test_names_and_errors(void) {
    printf("  names, lookup, create/mkdir/link/unlink/rmdir errors, chmod, timestamps\n");
    struct memdev m;
    struct kfs_fs *fs = fresh(&m, 4096, 0);
    kfs_ino_t f, d, x;
    char longname[300];
    memset(longname, 'q', sizeof longname);
    longname[255] = 0;
    EQ(kfs_create(fs, 1, "file", 0644, &f), 0);
    EQ(kfs_create(fs, 1, "file", 0644, &x), KFS_EEXIST);
    EQ(kfs_mkdir(fs, 1, "file", 0755, &x), KFS_EEXIST);
    EQ(kfs_create(fs, 1, longname, 0644, &x), 0);
    longname[255] = 'q'; longname[256] = 0;
    EQ(kfs_create(fs, 1, longname, 0644, &x), KFS_ENAMETOOLONG);
    EQ(kfs_create(fs, 1, "", 0644, &x), KFS_EINVAL);
    EQ(kfs_create(fs, 1, "a/b", 0644, &x), KFS_EINVAL);
    EQ(kfs_create(fs, 1, ".", 0644, &x), KFS_EEXIST);
    EQ(kfs_mkdir(fs, 1, "..", 0755, &x), KFS_EEXIST);
    EQ(kfs_create(fs, f, "inside-a-file", 0644, &x), KFS_ENOTDIR);
    EQ(kfs_lookup(fs, f, "x", &x), KFS_ENOTDIR);
    EQ(kfs_lookup(fs, 1, "missing", &x), KFS_ENOENT);
    EQ(kfs_mkdir(fs, 1, "dir", 0700, &d), 0);
    EQ(kfs_lookup(fs, d, ".", &x), 0); EQ(x, d);
    EQ(kfs_lookup(fs, d, "..", &x), 0); EQ(x, 1);
    EQ(kfs_lookup(fs, 1, "..", &x), 0); EQ(x, 1);
    struct kfs_stat st;
    EQ(kfs_stat(fs, 1, &st), 0); EQ(st.nlink, 3);
    EQ(kfs_stat(fs, d, &st), 0); EQ(st.mode, KFS_S_IFDIR | 0700); EQ(st.nlink, 2);
    T(st.crtime_ns > 1700000000000000000ull);
    uint64_t t0 = st.mtime_ns;
    EQ(kfs_chmod(fs, d, 0751), 0);
    EQ(kfs_stat(fs, d, &st), 0); EQ(st.mode, KFS_S_IFDIR | 0751); T(st.ctime_ns > t0); EQ(st.mtime_ns, t0);
    /* link */
    EQ(kfs_link(fs, d, "hard", f), 0);
    EQ(kfs_stat(fs, f, &st), 0); EQ(st.nlink, 2);
    EQ(kfs_link(fs, 1, "dirlink", d), KFS_EPERM);
    EQ(kfs_link(fs, 1, "file", f), KFS_EEXIST);
    EQ(kfs_link(fs, 1, "x", 12345), KFS_ENOENT);
    /* unlink / rmdir */
    EQ(kfs_unlink(fs, 1, "dir"), KFS_EISDIR);
    EQ(kfs_rmdir(fs, 1, "file"), KFS_ENOTDIR);
    EQ(kfs_rmdir(fs, 1, "dir"), KFS_ENOTEMPTY);
    EQ(kfs_rmdir(fs, d, "."), KFS_EINVAL);
    EQ(kfs_unlink(fs, 1, "nope"), KFS_ENOENT);
    EQ(kfs_unlink(fs, 1, "file"), 0);
    EQ(kfs_stat(fs, f, &st), 0); EQ(st.nlink, 1);
    EQ(kfs_write(fs, f, 0, "hello", 5), 5);
    EQ(kfs_unlink(fs, d, "hard"), 0);
    EQ(kfs_stat(fs, f, &st), KFS_ENOENT);
    EQ(kfs_rmdir(fs, 1, "dir"), 0);
    EQ(kfs_stat(fs, 1, &st), 0); EQ(st.nlink, 2);
    EQ(kfs_create(fs, d, "in-removed-dir", 0644, &x), KFS_ENOENT);
    EQ(kfs_read(fs, 1, 0, longname, 1), KFS_EISDIR);
    EQ(kfs_truncate(fs, 1, 0), KFS_EISDIR);
    EQ(kfs_readdir(fs, f, &t0, 0), KFS_ENOENT);
    T(strcmp(kfs_strerror(KFS_ECORRUPT), "unknown error") != 0);
    done(&m, fs);
}

static void test_symlinks(void) {
    printf("  symlinks (inline and block)\n");
    struct memdev m;
    struct kfs_fs *fs = fresh(&m, 4096, 0);
    kfs_ino_t s1, s2, x;
    char big[4100], buf[4100];
    for (int i = 0; i < 4000; i++) big[i] = (char)('a' + i % 26);
    big[4000] = 0;
    EQ(kfs_symlink(fs, 1, "short", "target/path", &s1), 0);
    EQ(kfs_symlink(fs, 1, "long", big, &s2), 0);
    big[4000] = 'x'; big[4001] = 0;
    EQ(kfs_symlink(fs, 1, "toolong", big, &x), KFS_ENAMETOOLONG);
    EQ(kfs_symlink(fs, 1, "empty", "", &x), KFS_EINVAL);
    EQ(kfs_readlink(fs, s1, buf, sizeof buf), 11); T(!strcmp(buf, "target/path"));
    EQ(kfs_readlink(fs, s1, buf, 5), 4); T(!strcmp(buf, "targ"));
    EQ(kfs_readlink(fs, s2, buf, sizeof buf), 4000); T(!memcmp(buf, big, 4000));
    EQ(kfs_readlink(fs, 1, buf, sizeof buf), KFS_EINVAL);
    EQ(kfs_read(fs, s1, 0, buf, 10), KFS_EINVAL);
    EQ(kfs_write(fs, s1, 0, buf, 10), KFS_EINVAL);
    struct kfs_stat st;
    EQ(kfs_stat(fs, s2, &st), 0); EQ(st.size, 4000); EQ(st.blocks, 1); EQ(st.mode & KFS_S_IFMT, KFS_S_IFLNK);
    EQ(kfs_stat(fs, s1, &st), 0); EQ(st.blocks, 0);
    EQ(kfs_unmount(fs), 0);
    EQ(fsck(&m), 0);
    EQ(kfs_mount(&m.bd, 0, &fs), 0);
    EQ(kfs_readlink(fs, s2, buf, sizeof buf), 4000); T(!memcmp(buf, big, 4000));
    EQ(kfs_unlink(fs, 1, "long"), 0);
    EQ(kfs_unlink(fs, 1, "short"), 0);
    done(&m, fs);
}

static void test_rw_basic(void) {
    printf("  read/write: unaligned, overwrite, append, truncate, zero tail, holes\n");
    struct memdev m;
    struct kfs_fs *fs = fresh(&m, 8192, 0);
    kfs_ino_t f;
    EQ(kfs_create(fs, 1, "f", 0644, &f), 0);
    uint8_t *a = malloc(1 << 20), *b = malloc(1 << 20);
    EQ(kfs_read(fs, f, 0, b, 100), 0);
    EQ(kfs_write(fs, f, 0, a, 0), 0);
    fillp(a, 1, 0, 10000);
    EQ(kfs_write(fs, f, 0, a, 10000), 10000);
    fillp(a, 2, 3, 5000);
    EQ(kfs_write(fs, f, 3, a, 5000), 5000);          /* unaligned overwrite */
    EQ(kfs_read(fs, f, 0, b, 20000), 10000);
    T(checkp(b, 1, 0, 3) && checkp(b + 3, 2, 3, 5000) && checkp(b + 5003, 1, 5003, 10000 - 5003));
    EQ(kfs_read(fs, f, 9999, b, 100), 1);
    EQ(kfs_read(fs, f, 10000, b, 100), 0);
    /* shrink, then grow: the old bytes must not come back */
    EQ(kfs_truncate(fs, f, 100), 0);
    EQ(kfs_truncate(fs, f, 9000), 0);
    EQ(kfs_read(fs, f, 0, b, 9000), 9000);
    T(checkp(b, 1, 0, 3) && checkp(b + 3, 2, 3, 97));
    int zero = 1;
    for (int i = 100; i < 9000; i++) if (b[i]) zero = 0;
    T(zero);
    /* write past the end leaves a hole */
    fillp(a, 3, 100000, 10);
    EQ(kfs_write(fs, f, 100000, a, 10), 10);
    struct kfs_stat st;
    EQ(kfs_stat(fs, f, &st), 0); EQ(st.size, 100010); EQ(st.blocks, 2);
    EQ(kfs_read(fs, f, 9000, b, 91000), 91000);
    zero = 1;
    for (int i = 0; i < 91000; i++) if (b[i]) zero = 0;
    T(zero);
    /* same size truncate is a no-op */
    EQ(kfs_truncate(fs, f, 100010), 0);
    EQ(kfs_truncate(fs, f, 0), 0);
    EQ(kfs_stat(fs, f, &st), 0); EQ(st.size, 0); EQ(st.blocks, 0);
    /* 1 MiB contiguous */
    fillp(a, 4, 0, 1 << 20);
    EQ(kfs_write(fs, f, 0, a, 1 << 20), 1 << 20);
    EQ(tree_depth(fs, f), 0);
    memset(b, 0, 1 << 20);
    EQ(kfs_read(fs, f, 0, b, 1 << 20), 1 << 20);
    T(checkp(b, 4, 0, 1 << 20));
    free(a); free(b);
    done(&m, fs);
}

static void test_large_fragmented(void) {
    printf("  large files: multi-level extent tree via interleaved writes, remount, truncate\n");
    struct memdev m;
    uint64_t nb = full ? 65536 : 24576;
    struct kfs_fs *fs = fresh(&m, nb, 8192);
    kfs_ino_t f1, f2;
    EQ(kfs_create(fs, 1, "one", 0644, &f1), 0);
    EQ(kfs_create(fs, 1, "two", 0644, &f2), 0);
    uint8_t blk[4096];
    uint32_t n = full ? 12000 : 4000;
    for (uint32_t i = 0; i < n; i++) {
        fillp(blk, 10, (uint64_t)i * 4096, 4096);
        if (kfs_write(fs, f1, (uint64_t)i * 4096, blk, 4096) != 4096) { T(0); break; }
        fillp(blk, 20, (uint64_t)i * 4096, 4096);
        if (kfs_write(fs, f2, (uint64_t)i * 4096, blk, 4096) != 4096) { T(0); break; }
    }
    uint32_t depth = tree_depth(fs, f1);
    printf("    %u blocks per file, extent tree depth %u\n", n, depth);
    T(depth >= 2);
    EQ(kfs_unmount(fs), 0);
    EQ(fsck(&m), 0);
    EQ(kfs_mount(&m.bd, 0, &fs), 0);
    uint8_t *b = malloc((size_t)n * 4096);
    EQ(kfs_read(fs, f1, 0, b, (size_t)n * 4096), (int64_t)n * 4096);
    T(checkp(b, 10, 0, (size_t)n * 4096));
    EQ(kfs_read(fs, f2, 0, b, (size_t)n * 4096), (int64_t)n * 4096);
    T(checkp(b, 20, 0, (size_t)n * 4096));
    struct kfs_statfs s0, s1;
    EQ(kfs_statfs(fs, &s0), 0);
    /* truncating a deep tree spans many transactions (orphan list) */
    EQ(kfs_truncate(fs, f1, 4096 * 7 + 5), 0);
    EQ(kfs_read(fs, f1, 0, b, (size_t)n * 4096), 4096 * 7 + 5);
    T(checkp(b, 10, 0, 4096 * 7 + 5));
    EQ(kfs_unlink(fs, 1, "two"), 0);
    EQ(kfs_statfs(fs, &s1), 0);
    T(s1.free_blocks >= s0.free_blocks + 2 * (uint64_t)n - 10);
    free(b);
    done(&m, fs);
}

static void test_sparse(void) {
    printf("  sparse files up to 16 TiB, EFBIG\n");
    struct memdev m;
    struct kfs_fs *fs = fresh(&m, 4096, 0);
    kfs_ino_t f;
    EQ(kfs_create(fs, 1, "sparse", 0644, &f), 0);
    uint64_t tb = 1ull << 40;
    EQ(kfs_write(fs, f, tb, "terabyte", 8), 8);
    EQ(kfs_write(fs, f, 1ull << 30, "gig", 3), 3);
    EQ(kfs_write(fs, f, KFS_MAX_FILE_SIZE - 4, "end!", 4), 4);
    EQ(kfs_write(fs, f, KFS_MAX_FILE_SIZE - 4, "end!!", 5), KFS_EFBIG);
    EQ(kfs_write(fs, f, KFS_MAX_FILE_SIZE, "x", 1), KFS_EFBIG);
    EQ(kfs_truncate(fs, f, KFS_MAX_FILE_SIZE + 1), KFS_EFBIG);
    struct kfs_stat st;
    EQ(kfs_stat(fs, f, &st), 0);
    EQ(st.size, KFS_MAX_FILE_SIZE);
    EQ(st.blocks, 3);
    char b[64];
    EQ(kfs_read(fs, f, tb - 4, b, 16), 16);
    T(!memcmp(b, "\0\0\0\0terabyte\0\0\0\0", 16));
    EQ(kfs_read(fs, f, KFS_MAX_FILE_SIZE - 8, b, 64), 8);
    T(!memcmp(b + 4, "end!", 4));
    EQ(kfs_truncate(fs, f, (1ull << 30) + 1), 0);
    EQ(kfs_stat(fs, f, &st), 0); EQ(st.blocks, 1);
    EQ(kfs_read(fs, f, 1ull << 30, b, 64), 1);
    EQ(b[0], 'g');
    done(&m, fs);
}

static int readdir_all(struct kfs_fs *fs, kfs_ino_t d, char (*names)[64], int max) {
    uint64_t c = 0;
    struct kfs_dirent de;
    int n = 0, r;
    while ((r = kfs_readdir(fs, d, &c, &de)) == 1) if (n < max) { memcpy(names[n], de.name, 63); names[n++][63] = 0; }
    return r < 0 ? r : n;
}

static void test_bigdir(void) {
    int N = full ? 12000 : 3000;
    printf("  big directory (%d entries): lookup, readdir, stable cookies, deletes\n", N);
    struct memdev m;
    want_inodes = (uint64_t)N + 1000;
    struct kfs_fs *fs = fresh(&m, 16384, 0);
    want_inodes = 0;
    kfs_ino_t d, x;
    EQ(kfs_mkdir(fs, 1, "big", 0755, &d), 0);
    char n[80];
    kfs_ino_t *inos = malloc(sizeof(kfs_ino_t) * (size_t)N);
    for (int i = 0; i < N; i++) {
        snprintf(n, sizeof n, "file-number-%06d%s", i, i % 7 ? "" : "-with-a-longer-tail-to-vary-record-sizes");
        if (kfs_create(fs, d, n, 0644, &inos[i]) < 0) { T(0); break; }
    }
    int bad = 0;
    for (int i = 0; i < N; i++) {
        snprintf(n, sizeof n, "file-number-%06d%s", i, i % 7 ? "" : "-with-a-longer-tail-to-vary-record-sizes");
        if (kfs_lookup(fs, d, n, &x) < 0 || x != inos[i]) bad++;
    }
    EQ(bad, 0);
    char (*names)[64] = malloc(64 * (size_t)(N + 10));
    EQ(readdir_all(fs, d, names, N + 10), N + 2);
    struct kfs_stat st;
    EQ(kfs_stat(fs, d, &st), 0);
    struct kfs_buf *hb;
    uint64_t p;
    struct kfs_iref ir;
    EQ(kfs_iget(fs, d, &ir), 0);
    EQ(kfs_dir_map(fs, &ir, 0, &p), 0);
    EQ(kfs_bread(fs, p, KFS_BT_DIRHDR, d, &hb), 0);
    uint32_t gd = ((struct kfs_ddirhdr *)hb->data)->global_depth, nl = ((struct kfs_ddirhdr *)hb->data)->nleaves;
    kfs_brelse(fs, hb);
    kfs_iput(fs, &ir);
    printf("    %u leaves, global depth %u (index %s), directory size %llu\n", nl, gd,
           gd > KFS_DIR_INLINE_DEPTH ? "in external blocks" : "inline", (unsigned long long)st.size);
    /* cookie stability: walk half, mutate other names, finish; every untouched name exactly once */
    uint8_t *seen = calloc((size_t)N, 1);
    uint64_t c = 0;
    struct kfs_dirent de;
    int steps = 0, r, dup = 0;
    while ((r = kfs_readdir(fs, d, &c, &de)) == 1) {
        int idx;
        if (sscanf(de.name, "file-number-%d", &idx) == 1 && idx >= 0 && idx < N) { if (seen[idx]++) dup++; }
        if (++steps == N / 2) {
            for (int i = 0; i < 300; i++) {
                snprintf(n, sizeof n, "churn-%d", i);
                EQ(kfs_create(fs, d, n, 0644, &x), 0);
            }
            for (int i = 0; i < 300; i += 2) { snprintf(n, sizeof n, "churn-%d", i); EQ(kfs_unlink(fs, d, n), 0); }
        }
    }
    EQ(r, 0);
    EQ(dup, 0);
    int missing = 0;
    for (int i = 0; i < N; i++) if (!seen[i]) missing++;
    EQ(missing, 0);
    /* delete two thirds, readdir again */
    for (int i = 0; i < N; i++) {
        if (i % 3 == 0) continue;
        snprintf(n, sizeof n, "file-number-%06d%s", i, i % 7 ? "" : "-with-a-longer-tail-to-vary-record-sizes");
        if (kfs_unlink(fs, d, n) < 0) { T(0); break; }
    }
    EQ(readdir_all(fs, d, names, N + 10), (N + 2) / 3 + 150 + 2);
    EQ(kfs_unmount(fs), 0);
    EQ(fsck(&m), 0);
    EQ(kfs_mount(&m.bd, 0, &fs), 0);
    EQ(kfs_lookup(fs, d, "file-number-000003", &x), 0);
    EQ(kfs_lookup(fs, d, "file-number-000004", &x), KFS_ENOENT);
    free(seen); free(names); free(inos);
    done(&m, fs);
}

/* Past global depth 9 the index moves to external blocks; long names (15 per leaf) and
 * hard links (no inode cost) get there quickly. */
static void test_external_index(void) {
    int N = full ? 20000 : 9000;
    printf("  directory index in external blocks (%d long names, hard links)\n", N);
    struct memdev m;
    struct kfs_fs *fs = fresh(&m, 16384, 0);
    kfs_ino_t d, t, x;
    EQ(kfs_mkdir(fs, 1, "idx", 0755, &d), 0);
    EQ(kfs_create(fs, 1, "target", 0644, &t), 0);
    char n[300];
    for (int i = 0; i < N; i++) {
        snprintf(n, sizeof n, "%06d-%0240d", i, i);
        if (kfs_link(fs, d, n, t) < 0) { T(0); break; }
    }
    struct kfs_stat st;
    EQ(kfs_stat(fs, t, &st), 0); EQ(st.nlink, N + 1);
    struct kfs_iref ir;
    struct kfs_buf *hb;
    uint64_t p;
    EQ(kfs_iget(fs, d, &ir), 0);
    EQ(kfs_dir_map(fs, &ir, 0, &p), 0);
    EQ(kfs_bread(fs, p, KFS_BT_DIRHDR, d, &hb), 0);
    uint32_t gd = ((struct kfs_ddirhdr *)hb->data)->global_depth;
    kfs_brelse(fs, hb);
    kfs_iput(fs, &ir);
    printf("    global depth %u\n", gd);
    T(gd > KFS_DIR_INLINE_DEPTH);
    EQ(kfs_unmount(fs), 0);
    EQ(fsck(&m), 0);
    EQ(kfs_mount(&m.bd, 0, &fs), 0);
    int bad = 0;
    for (int i = 0; i < N; i += 7) { snprintf(n, sizeof n, "%06d-%0240d", i, i); if (kfs_lookup(fs, d, n, &x) < 0 || x != t) bad++; }
    EQ(bad, 0);
    uint64_t c = 0;
    struct kfs_dirent de;
    int cnt = 0;
    while (kfs_readdir(fs, d, &c, &de) == 1) cnt++;
    EQ(cnt, N + 2);
    for (int i = 0; i < N; i++) { snprintf(n, sizeof n, "%06d-%0240d", i, i); if (kfs_unlink(fs, d, n) < 0) { T(0); break; } }
    EQ(kfs_rmdir(fs, 1, "idx"), 0);
    EQ(kfs_stat(fs, t, &st), 0); EQ(st.nlink, 1);
    done(&m, fs);
}

static void test_deep_and_rename(void) {
    printf("  deep tree, rename edge cases, '..' and link counts\n");
    struct memdev m;
    struct kfs_fs *fs = fresh(&m, 8192, 1024);
    kfs_ino_t cur = 1, lvl[300], x;
    int depth = 250;
    for (int i = 0; i < depth; i++) { EQ(kfs_mkdir(fs, cur, "d", 0755, &lvl[i]), 0); cur = lvl[i]; }
    /* moving an ancestor into its descendant must fail, at any distance */
    EQ(kfs_rename(fs, 1, "d", cur, "loop"), KFS_EINVAL);
    EQ(kfs_rename(fs, lvl[10], "d", lvl[200], "loop"), KFS_EINVAL);
    EQ(kfs_rename(fs, lvl[10], "d", lvl[11], "self"), KFS_EINVAL);
    /* move a deep subtree up to the root */
    EQ(kfs_rename(fs, lvl[99], "d", 1, "moved"), 0);
    EQ(kfs_lookup(fs, lvl[100], "..", &x), 0); EQ(x, 1);
    struct kfs_stat st;
    EQ(kfs_stat(fs, 1, &st), 0); EQ(st.nlink, 4);
    EQ(kfs_stat(fs, lvl[99], &st), 0); EQ(st.nlink, 2);
    kfs_ino_t a, b, d1, d2, f;
    EQ(kfs_create(fs, 1, "a", 0644, &a), 0);
    EQ(kfs_create(fs, 1, "b", 0644, &b), 0);
    EQ(kfs_mkdir(fs, 1, "d1", 0755, &d1), 0);
    EQ(kfs_mkdir(fs, 1, "d2", 0755, &d2), 0);
    EQ(kfs_create(fs, d2, "f", 0644, &f), 0);
    EQ(kfs_rename(fs, 1, "a", 1, "a"), 0);
    EQ(kfs_rename(fs, 1, "missing", 1, "z"), KFS_ENOENT);
    EQ(kfs_rename(fs, 1, "a", 1, "d1"), KFS_EISDIR);
    EQ(kfs_rename(fs, 1, "d1", 1, "a"), KFS_ENOTDIR);
    EQ(kfs_rename(fs, 1, "d1", 1, "d2"), KFS_ENOTEMPTY);
    EQ(kfs_rename(fs, 1, ".", 1, "x"), KFS_EINVAL);
    EQ(kfs_rename(fs, 1, "a", 1, ".."), KFS_EINVAL);
    EQ(kfs_rename(fs, 1, "a", 1, "b"), 0);              /* replaces b, b's inode freed */
    EQ(kfs_stat(fs, b, &st), KFS_ENOENT);
    EQ(kfs_lookup(fs, 1, "b", &x), 0); EQ(x, a);
    EQ(kfs_lookup(fs, 1, "a", &x), KFS_ENOENT);
    EQ(kfs_link(fs, 1, "b2", a), 0);
    EQ(kfs_rename(fs, 1, "b", 1, "b2"), 0);             /* same inode: no-op */
    EQ(kfs_lookup(fs, 1, "b", &x), 0);
    EQ(kfs_stat(fs, a, &st), 0); EQ(st.nlink, 2);
    EQ(kfs_stat(fs, 1, &st), 0);
    uint32_t rootlinks = st.nlink;
    EQ(kfs_rename(fs, 1, "d2", 1, "d1"), 0);   /* d1 is empty: replaced */
    EQ(kfs_stat(fs, d1, &st), KFS_ENOENT);
    EQ(kfs_stat(fs, 1, &st), 0); EQ(st.nlink, rootlinks - 1);
    EQ(kfs_rename(fs, 1, "d1", lvl[5], "nested"), 0);
    EQ(kfs_lookup(fs, d2, "..", &x), 0); EQ(x, lvl[5]);
    EQ(kfs_stat(fs, lvl[5], &st), 0); EQ(st.nlink, 4);
    EQ(kfs_rename(fs, d2, "f", 1, "f-at-root"), 0);
    EQ(kfs_rmdir(fs, lvl[5], "nested"), 0);
    done(&m, fs);
}

static void test_enospc(void) {
    printf("  ENOSPC: fill blocks and inodes, delete everything, all space returns\n");
    struct memdev m;
    struct kfs_fs *fs = fresh(&m, 2048, 512);
    struct kfs_statfs s0, s1, s2;
    EQ(kfs_statfs(fs, &s0), 0);
    uint8_t *buf = malloc(1 << 16);
    memset(buf, 0xAB, 1 << 16);
    int nf = 0, hit = 0;
    char n[32];
    for (; nf < 1000 && !hit; nf++) {
        kfs_ino_t f;
        snprintf(n, sizeof n, "f%d", nf);
        int r = kfs_create(fs, 1, n, 0644, &f);
        if (r == KFS_ENOSPC) { hit = 1; break; }
        EQ(r, 0);
        for (int k = 0; k < 4; k++) {
            int64_t w = kfs_write(fs, f, (uint64_t)k << 16, buf, 1 << 16);
            if (w != 1 << 16) { T(w >= 0 || w == KFS_ENOSPC); hit = 1; break; }
        }
    }
    T(hit);
    EQ(kfs_statfs(fs, &s1), 0);
    T(s1.free_blocks < 8);
    kfs_ino_t x;
    T(kfs_mkdir(fs, 1, "no-room", 0755, &x) == KFS_ENOSPC || kfs_write(fs, x, 0, buf, 1 << 16) != 1 << 16);
    EQ(kfs_sync(fs), 0);
    EQ(kfs_unmount(fs), 0);
    EQ(fsck(&m), 0);
    EQ(kfs_mount(&m.bd, 0, &fs), 0);
    for (int i = 0; i <= nf; i++) { snprintf(n, sizeof n, "f%d", i); kfs_unlink(fs, 1, n); }
    kfs_rmdir(fs, 1, "no-room");
    EQ(kfs_statfs(fs, &s2), 0);
    EQ(s2.free_blocks, s0.free_blocks);
    EQ(s2.free_inodes, s0.free_inodes);
    /* inode exhaustion */
    int created = 0;
    for (int i = 0; i < 100000; i++) {
        snprintf(n, sizeof n, "i%d", i);
        int r = kfs_create(fs, 1, n, 0644, &x);
        if (r == KFS_ENOSPC) break;
        if (r < 0) { EQ(r, 0); break; }
        created++;
    }
    EQ(kfs_statfs(fs, &s1), 0);
    EQ(s1.free_inodes, 0);
    EQ(kfs_unmount(fs), 0);
    EQ(fsck(&m), 0);
    EQ(kfs_mount(&m.bd, 0, &fs), 0);
    for (int i = 0; i < created; i++) { snprintf(n, sizeof n, "i%d", i); if (kfs_unlink(fs, 1, n) < 0) { T(0); break; } }
    EQ(kfs_statfs(fs, &s2), 0);
    EQ(s2.free_inodes, s0.free_inodes);
    printf("    %d files filled the volume; %d empty files used all inodes; all space returned\n", nf, created);
    free(buf);
    done(&m, fs);
}

static void test_holds(void) {
    printf("  open-file holds: unlink while held, orphan survives remount/crash\n");
    struct memdev m;
    struct kfs_fs *fs = fresh(&m, 4096, 0);
    struct kfs_statfs s0, s1;
    EQ(kfs_statfs(fs, &s0), 0);
    kfs_ino_t f, g;
    uint8_t buf[20000];
    fillp(buf, 9, 0, sizeof buf);
    EQ(kfs_create(fs, 1, "open", 0644, &f), 0);
    EQ(kfs_write(fs, f, 0, buf, sizeof buf), sizeof buf);
    EQ(kfs_inode_hold(fs, f), 0);
    EQ(kfs_inode_hold(fs, f), 0);
    EQ(kfs_unlink(fs, 1, "open"), 0);
    struct kfs_stat st;
    EQ(kfs_stat(fs, f, &st), 0); EQ(st.nlink, 0);
    memset(buf, 0, sizeof buf);
    EQ(kfs_read(fs, f, 0, buf, sizeof buf), sizeof buf); T(checkp(buf, 9, 0, sizeof buf));
    EQ(kfs_write(fs, f, 20000, "more", 4), 4);
    EQ(kfs_inode_release(fs, f), 0);
    EQ(kfs_stat(fs, f, &st), 0);                 /* still held once */
    EQ(kfs_sync(fs), 0);
    EQ(fsck(&m), 0);                             /* unclean image: orphan with nlink 0 is fine */
    uint8_t *img = malloc(4096ull * 4096);
    memcpy(img, m.data, 4096ull * 4096);          /* crash while held */
    EQ(kfs_inode_release(fs, f), 0);
    EQ(kfs_stat(fs, f, &st), KFS_ENOENT);
    EQ(kfs_inode_release(fs, f), KFS_EINVAL);
    EQ(kfs_statfs(fs, &s1), 0); EQ(s1.free_blocks, s0.free_blocks);
    EQ(kfs_create(fs, 1, "g", 0644, &g), 0);
    EQ(kfs_inode_hold(fs, g), 0);
    EQ(kfs_unlink(fs, 1, "g"), 0);
    done(&m, fs);                                 /* unmount frees the still-held orphan */
    struct memdev c;
    memdev_init_from(&c, img, 4096);
    EQ(kfs_mount(&c.bd, 0, &fs), 0);              /* mount finishes the delete */
    EQ(kfs_stat(fs, f, &st), KFS_ENOENT);
    EQ(kfs_statfs(fs, &s1), 0); EQ(s1.free_blocks, s0.free_blocks);
    done(&c, fs);
    free(img);
}

/* Milestone 4: owners of new inodes (kfs_set_creds), kfs_chown, kfs_utimens, special mode
 * bits, persistence across remount and a crash, read-only mounts. */
static void test_owner_times(void) {
    printf("  ownership: set_creds, chown, utimens, setuid/setgid/sticky bits, crash, read-only\n");
    struct memdev m;
    struct kfs_fs *fs = fresh(&m, 4096, 0);
    struct kfs_stat st;
    kfs_ino_t f, d, l, x;
    EQ(kfs_create(fs, 1, "rootfile", 0644, &x), 0);
    EQ(kfs_stat(fs, x, &st), 0); EQ(st.uid, 0); EQ(st.gid, 0);      /* default owner 0:0 */
    kfs_set_creds(fs, 1000, 100);
    EQ(kfs_create(fs, 1, "f", 04755, &f), 0);
    EQ(kfs_mkdir(fs, 1, "tmp", 01777, &d), 0);
    EQ(kfs_symlink(fs, 1, "l", "f", &l), 0);
    EQ(kfs_stat(fs, f, &st), 0); EQ(st.uid, 1000); EQ(st.gid, 100); EQ(st.mode, KFS_S_IFREG | 04755);
    EQ(kfs_stat(fs, d, &st), 0); EQ(st.uid, 1000); EQ(st.gid, 100); EQ(st.mode, KFS_S_IFDIR | 01777);
    EQ(kfs_stat(fs, l, &st), 0); EQ(st.uid, 1000); EQ(st.gid, 100); EQ(st.mode, KFS_S_IFLNK | 0777);
    EQ(kfs_chmod(fs, d, 02775), 0);
    EQ(kfs_stat(fs, d, &st), 0); EQ(st.mode, KFS_S_IFDIR | 02775);
    EQ(kfs_chmod(fs, f, 0177777), 0);                          /* type bits are not changeable */
    EQ(kfs_stat(fs, f, &st), 0); EQ(st.mode, KFS_S_IFREG | 07777);
    EQ(kfs_chmod(fs, f, 06750), 0);
    kfs_set_creds(fs, 0, 0);
    uint64_t c0 = st.ctime_ns, m0 = st.mtime_ns;
    EQ(kfs_chown(fs, f, 2000, KFS_ID_KEEP), 0);
    EQ(kfs_stat(fs, f, &st), 0); EQ(st.uid, 2000); EQ(st.gid, 100); T(st.ctime_ns > c0); EQ(st.mtime_ns, m0);
    EQ(st.mode, KFS_S_IFREG | 06750);                          /* the library keeps the bits */
    EQ(kfs_chown(fs, f, KFS_ID_KEEP, 5), 0);
    EQ(kfs_stat(fs, f, &st), 0); EQ(st.uid, 2000); EQ(st.gid, 5);
    EQ(kfs_chown(fs, l, 7, 8), 0);                             /* symlinks have owners too */
    EQ(kfs_stat(fs, l, &st), 0); EQ(st.uid, 7); EQ(st.gid, 8);
    EQ(kfs_chown(fs, 4000, 1, 1), KFS_ENOENT);
    c0 = st.ctime_ns;
    EQ(kfs_utimens(fs, f, 1111111111000000001ull, 1222222222000000002ull), 0);
    EQ(kfs_stat(fs, f, &st), 0); EQ(st.atime_ns, 1111111111000000001ull);
    EQ(st.mtime_ns, 1222222222000000002ull); T(st.ctime_ns > c0);
    EQ(kfs_utimens(fs, f, KFS_TIME_KEEP, 5), 0);
    EQ(kfs_stat(fs, f, &st), 0); EQ(st.atime_ns, 1111111111000000001ull); EQ(st.mtime_ns, 5);
    EQ(kfs_utimens(fs, f, 6, KFS_TIME_KEEP), 0);
    EQ(kfs_stat(fs, f, &st), 0); EQ(st.atime_ns, 6); EQ(st.mtime_ns, 5);
    EQ(kfs_utimens(fs, d, 0, 0), 0);
    EQ(kfs_stat(fs, d, &st), 0); EQ(st.atime_ns, 0); EQ(st.mtime_ns, 0);
    EQ(kfs_utimens(fs, 4000, 1, 1), KFS_ENOENT);
    /* a crash after sync keeps everything; the change after the sync may or may not be there */
    EQ(kfs_sync(fs), 0);
    EQ(kfs_chown(fs, d, 3000, 3000), 0);
    EQ(kfs_sync(fs), 0);
    uint8_t *img = malloc(4096ull * 4096);
    memcpy(img, m.data, 4096ull * 4096);
    EQ(kfs_unmount(fs), 0);
    struct memdev c;
    memdev_init_from(&c, img, 4096);
    EQ(kfs_mount(&c.bd, 0, &fs), 0);
    EQ(kfs_stat(fs, f, &st), 0); EQ(st.uid, 2000); EQ(st.gid, 5); EQ(st.mode, KFS_S_IFREG | 06750);
    EQ(st.atime_ns, 6); EQ(st.mtime_ns, 5);
    EQ(kfs_stat(fs, d, &st), 0); EQ(st.uid, 3000); EQ(st.gid, 3000); EQ(st.mode, KFS_S_IFDIR | 02775);
    EQ(kfs_stat(fs, x, &st), 0); EQ(st.uid, 0);
    /* creds are per mount: a fresh mount creates root-owned inodes again */
    EQ(kfs_create(fs, 1, "after", 0600, &x), 0);
    EQ(kfs_stat(fs, x, &st), 0); EQ(st.uid, 0); EQ(st.gid, 0);
    done(&c, fs);
    free(img);
    /* read-only mounts refuse both calls */
    EQ(kfs_mount(&m.bd, KFS_MOUNT_RDONLY, &fs), 0);
    EQ(kfs_chown(fs, f, 1, 1), KFS_EROFS);
    EQ(kfs_utimens(fs, f, 1, 1), KFS_EROFS);
    EQ(kfs_stat(fs, f, &st), 0); EQ(st.uid, 2000);
    done(&m, fs);
}

static void test_io_errors(void) {
    printf("  I/O errors: failing writes during commit, recovery afterwards\n");
    struct memdev m;
    struct kfs_fs *fs = fresh(&m, 4096, 0);
    kfs_ino_t f, x;
    EQ(kfs_create(fs, 1, "kept", 0644, &f), 0);
    EQ(kfs_write(fs, f, 0, "data", 4), 4);
    EQ(kfs_sync(fs), 0);
    EQ(kfs_create(fs, 1, "lost", 0644, &x), 0);
    m.fail_write_at = 2;     /* the commit's second write fails */
    T(kfs_sync(fs) == KFS_EIO);
    EQ(kfs_create(fs, 1, "after", 0644, &x), KFS_EIO);
    T(kfs_unmount(fs) < 0);   /* the fs is freed anyway */
    EQ(kfs_mount(&m.bd, 0, &fs), 0);
    EQ(kfs_lookup(fs, 1, "kept", &x), 0);
    EQ(kfs_lookup(fs, 1, "lost", &x), KFS_ENOENT);
    m.fail_read_at = 1;
    kfs_ino_t y;
    int r = kfs_lookup(fs, 1, "kept", &y);
    T(r == 0 || r == KFS_EIO);
    m.fail_read_at = 0;
    done(&m, fs);
}

static void test_backup_sb_and_journal_wrap(void) {
    printf("  backup superblock, journal wrap-around, remount persistence\n");
    struct memdev m;
    struct kfs_fs *fs = fresh(&m, 4096, 0);
    kfs_ino_t d, f;
    EQ(kfs_mkdir(fs, 1, "d", 0755, &d), 0);
    char n[32];
    uint32_t wraps = 0, last_head = 0;
    for (int i = 0; i < 3000; i++) {
        snprintf(n, sizeof n, "f%d", i % 50);
        if (kfs_lookup(fs, d, n, &f) == 0) EQ(kfs_unlink(fs, d, n), 0);
        else EQ(kfs_create(fs, d, n, 0644, &f), 0);
        if (i % 3 == 0) EQ(kfs_sync(fs), 0);
        if (fs->j.head < last_head) wraps++;
        last_head = fs->j.head;
    }
    printf("    log wrapped %u times, %llu commits, %llu checkpoints\n", wraps,
           (unsigned long long)fs->j.commits, (unsigned long long)fs->j.checkpoints);
    T(wraps >= 2);
    EQ(kfs_unmount(fs), 0);
    EQ(fsck(&m), 0);
    /* destroy the primary superblock: mount falls back to the backup and repairs it */
    memset(m.data, 0x5A, 4096);
    T(fsck(&m) > 0);
    EQ(kfs_probe(&m.bd), 0);
    EQ(kfs_mount(&m.bd, 0, &fs), 0);
    EQ(kfs_lookup(fs, 1, "d", &f), 0);
    EQ(kfs_unmount(fs), 0);
    EQ(fsck(&m), 0);
    /* a crash with a dirty journal: read-only mount replays in memory only */
    EQ(kfs_mount(&m.bd, 0, &fs), 0);
    EQ(kfs_create(fs, 1, "post", 0644, &f), 0);
    EQ(kfs_sync(fs), 0);
    uint8_t *img = malloc(4096ull * 4096);
    memcpy(img, m.data, 4096ull * 4096);      /* "power cut" now: journal holds the create */
    EQ(kfs_unmount(fs), 0);
    struct memdev c;
    memdev_init_from(&c, img, 4096);
    EQ(kfs_mount(&c.bd, KFS_MOUNT_RDONLY, &fs), 0);
    struct kfs_statfs sf;
    EQ(kfs_statfs(fs, &sf), 0);
    T(sf.journal_replayed_txns >= 1);
    EQ(kfs_lookup(fs, 1, "post", &f), 0);
    EQ(kfs_unmount(fs), 0);
    T(!memcmp(img, c.data, 4096ull * 4096));   /* nothing written */
    EQ(kfs_mount(&c.bd, 0, &fs), 0);
    EQ(kfs_lookup(fs, 1, "post", &f), 0);
    EQ(kfs_unmount(fs), 0);
    EQ(fsck(&c), 0);
    memdev_free(&c);
    free(img);
    memdev_free(&m);
}

int main(int argc, char **argv) {
    full = !(argc > 1 && !strcmp(argv[1], "quick"));
    kfs_log_quiet = 1;
    printf("functional tests (%s)\n", full ? "full" : "quick");
    test_format_probe();
    test_names_and_errors();
    test_symlinks();
    test_rw_basic();
    test_sparse();
    test_large_fragmented();
    test_bigdir();
    test_external_index();
    test_deep_and_rename();
    test_enospc();
    test_holds();
    test_owner_times();
    test_io_errors();
    test_backup_sb_and_journal_wrap();
    printf("functional tests: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
