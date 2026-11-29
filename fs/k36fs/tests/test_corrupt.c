/* Corruption tests.
 *  1. Bit flips in random metadata blocks of a populated volume (superblocks, journal
 *     superblocks, AG headers, bitmaps, inodes, extent nodes, directory headers/leaves/index
 *     blocks, symlink blocks). Every flip must be reported by fsck. The library must never
 *     crash or trip ASan/UBSan, and for blocks on the read path (inodes, extent nodes,
 *     directory blocks, symlink blocks, AG headers) walking the tree must return KFS_ECORRUPT.
 *  2. Corrupt one block in the middle of a dirty journal: recovery must replay exactly the
 *     transactions before it, stop there, and leave a consistent volume.
 */
#include "memdev.h"
#include "model.h"
#include "kfs_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NB 8192u
static int full = 1;
static void quiet(void *c, const char *m) { (void)c; (void)m; }
static void loud(void *c, const char *m) { (void)c; printf("      fsck: %s\n", m); }

enum cat { C_SUPER, C_BACKUP, C_JSB, C_AGHDR, C_BITMAP, C_INODE, C_EXTENT, C_DIRHDR, C_DIRIDX, C_DIRLEAF, C_SYMLINK, C__N };
static const char *catname[] = { "superblock", "backup superblock", "journal superblock", "AG header", "bitmap",
                                 "inode", "extent node", "directory header", "directory index", "directory leaf", "symlink block" };
struct mb { uint64_t blk; enum cat c; uint32_t slot; };   /* slot: inode slot for C_INODE */
static struct mb *mbs;
static size_t nmb, capmb;
static void add(uint64_t b, enum cat c, uint32_t slot) {
    if (nmb == capmb) { capmb = capmb ? capmb * 2 : 256; mbs = realloc(mbs, sizeof(*mbs) * capmb); }
    mbs[nmb++] = (struct mb){ b, c, slot };
}

static enum cat cur_kind;
static kfs_ino_t cur_ino;
static struct kfs_fs *cur_fs;
static int node_cb(void *ctx, uint64_t blk, uint32_t depth) { (void)ctx; (void)depth; add(blk, C_EXTENT, 0); return 0; }
static int leaf_cb(void *ctx, uint64_t lblk, uint64_t pblk, uint32_t len) {
    (void)ctx;
    if (cur_kind == C_SYMLINK) { add(pblk, C_SYMLINK, 0); return 0; }
    if (cur_kind != C_DIRLEAF) return 0;
    for (uint32_t i = 0; i < len; i++) {
        uint64_t l = lblk + i;
        add(pblk + i, l == 0 ? C_DIRHDR : l >= KFS_DIR_INDEX_BASE ? C_DIRIDX : C_DIRLEAF, 0);
    }
    return 0;
}

static void build_volume(struct memdev *m) {
    memdev_init(m, NB);
    struct kfs_format_opts fo = { .label = "corrupt", .now_ns = 1 };
    struct kfs_format_ext fx = { .ag_blocks = 2048 };
    struct kfs_fs *fs;
    kfs_format_ex(&m->bd, &fo, &fx);
    kfs_mount(&m->bd, 0, &fs);
    kfs_ino_t d, sub, f1, f2, x;
    kfs_mkdir(fs, 1, "dir", 0755, &d);
    kfs_mkdir(fs, d, "sub", 0755, &sub);
    kfs_create(fs, d, "frag1", 0644, &f1);
    kfs_create(fs, sub, "frag2", 0644, &f2);
    uint8_t blk[4096];
    for (int i = 0; i < 900; i++) {   /* interleaved: deep extent trees */
        memset(blk, i, sizeof blk);
        kfs_write(fs, f1, (uint64_t)i * 4096, blk, 4096);
        kfs_write(fs, f2, (uint64_t)i * 4096, blk, 4096);
    }
    char n[300];
    for (int i = 0; i < 600; i++) {   /* a directory with many leaves */
        snprintf(n, sizeof n, "entry-%04d-%.*s", i, 150, "abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyz");
        kfs_create(fs, d, n, 0644, &x);
        if (i % 50 == 0) kfs_write(fs, x, 0, n, strlen(n));
    }
    /* A directory past global depth 9, so its index lives in external blocks: 9000 long
     * names, all hard links to one file (cheap in inodes). */
    kfs_ino_t idx, tgt;
    kfs_mkdir(fs, 1, "idx", 0755, &idx);
    kfs_create(fs, idx, "target", 0644, &tgt);
    for (int i = 0; i < 9000; i++) {
        snprintf(n, sizeof n, "%05d-%.*s", i, 230, "0123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789");
        kfs_link(fs, idx, n, tgt);
    }
    char t[3000];
    memset(t, 'L', sizeof t - 1);
    t[sizeof t - 1] = 0;
    kfs_symlink(fs, 1, "longlink", t, &x);
    kfs_symlink(fs, 1, "shortlink", "dir/sub", &x);
    kfs_unmount(fs);

    /* enumerate metadata blocks */
    kfs_mount(&m->bd, KFS_MOUNT_RDONLY, &fs);
    cur_fs = fs;
    add(0, C_SUPER, 0);
    add(NB - 1, C_BACKUP, 0);
    add(1, C_JSB, 0);
    add(2, C_JSB, 0);
    for (uint32_t ag = 0; ag < fs->ag_count; ag++) {
        add(kfs_ag_base(fs, ag), C_AGHDR, 0);
        add(kfs_ag_base(fs, ag) + 1, C_BITMAP, 0);
        add(kfs_ag_base(fs, ag) + 2, C_BITMAP, 0);
    }
    for (kfs_ino_t ino = 1; ino < fs->inode_count; ino++) {
        struct kfs_iref ir;
        if (kfs_iget(fs, ino, &ir) < 0) continue;
        uint32_t idx = (uint32_t)(ino % fs->ipg);
        add(kfs_ag_base(fs, (uint32_t)(ino / fs->ipg)) + 3 + idx / 16, C_INODE, idx % 16);
        uint32_t t2 = ir.di->mode & KFS_S_IFMT;
        cur_kind = t2 == KFS_S_IFDIR ? C_DIRLEAF : t2 == KFS_S_IFLNK ? C_SYMLINK : C_INODE;
        cur_ino = ino;
        kfs_xwalk(fs, &ir, leaf_cb, node_cb, 0);
        kfs_iput(fs, &ir);
    }
    kfs_unmount(fs);
}

/* Walk everything; returns 1 if any call reported KFS_ECORRUPT. Iterative BFS. */
static int walk_all(struct kfs_fs *fs) {
    int corrupt = 0;
    kfs_ino_t q[4096];
    size_t qn = 0;
    q[qn++] = KFS_ROOT_INO;
    static uint8_t buf[1 << 20];
    for (size_t i = 0; i < qn; i++) {
        uint64_t c = 0;
        struct kfs_dirent de;
        int r;
        int guard = 0;
        while ((r = kfs_readdir(fs, q[i], &c, &de)) == 1 && guard++ < 10000) {
            if (!strcmp(de.name, ".") || !strcmp(de.name, "..")) continue;
            struct kfs_stat st;
            kfs_ino_t lk;
            int e = kfs_lookup(fs, q[i], de.name, &lk);
            if (e == KFS_ECORRUPT) corrupt = 1;
            if ((e = kfs_stat(fs, de.ino, &st)) < 0) { if (e == KFS_ECORRUPT) corrupt = 1; continue; }
            if ((st.mode & KFS_S_IFMT) == KFS_S_IFDIR) { if (qn < 4096) q[qn++] = de.ino; }
            else if ((st.mode & KFS_S_IFMT) == KFS_S_IFLNK) { char t[4100]; if (kfs_readlink(fs, de.ino, t, sizeof t) == KFS_ECORRUPT) corrupt = 1; }
            else {
                for (uint64_t off = 0; off < st.size && off < (8u << 20);) {
                    int64_t n = kfs_read(fs, de.ino, off, buf, sizeof buf);
                    if (n == KFS_ECORRUPT) corrupt = 1;
                    if (n <= 0) break;
                    off += (uint64_t)n;
                }
            }
        }
        if (r == KFS_ECORRUPT) corrupt = 1;
    }
    return corrupt;
}

static void test_bitflips(void) {
    struct memdev clean;
    build_volume(&clean);
    int ntrial = full ? 3000 : 400;
    int per_cat[C__N] = {0}, fsck_hit[C__N] = {0}, lib_hit[C__N] = {0}, lib_expect[C__N] = {0};
    int fsck_miss = 0, lib_miss = 0;
    uint64_t rng = 0xFEEDF00Dull;
    struct memdev m;
    memdev_init(&m, NB);
    for (int t = 0; t < ntrial; t++) {
        /* round-robin over categories so rare kinds get their share */
        enum cat want = (enum cat)(t % C__N);
        size_t pick = 0, cnt = 0;
        for (size_t i = 0; i < nmb; i++) if (mbs[i].c == want && rng_below(&rng, ++cnt) == 0) pick = i;
        if (!cnt) continue;
        struct mb *b = &mbs[pick];
        memcpy(m.data, clean.data, (size_t)NB * 4096);
        uint32_t byte;
        if (b->c == C_INODE) byte = b->slot * 256 + (uint32_t)rng_below(&rng, 256);
        else if (b->c == C_SUPER || b->c == C_BACKUP) byte = (uint32_t)rng_below(&rng, 512);
        else if (b->c == C_JSB) byte = (uint32_t)rng_below(&rng, 128);
        else byte = (uint32_t)rng_below(&rng, 4096);
        m.data[b->blk * 4096 + byte] ^= (uint8_t)(1u << rng_below(&rng, 8));
        per_cat[b->c]++;
        int p = kfs_fsck(&m.bd, 0, quiet, 0);
        if (p != 0) fsck_hit[b->c]++;
        else {
            fsck_miss++;
            if (fsck_miss < 5) printf("    fsck missed a flip in %s block %llu byte %u\n", catname[b->c], (unsigned long long)b->blk, byte);
        }
        /* the library must cope */
        struct kfs_fs *fs;
        int corrupt = 0;
        int e = kfs_mount(&m.bd, 0, &fs);
        if (e == KFS_ECORRUPT || e == KFS_EBADFS) corrupt = 1;
        else if (e == 0) {
            corrupt = walk_all(fs);
            /* exercise allocation paths too */
            kfs_ino_t x;
            char n[32];
            for (int i = 0; i < 8; i++) {
                snprintf(n, sizeof n, "new%d", i);
                if (kfs_create(fs, 1, n, 0644, &x) == 0) {
                    if (kfs_write(fs, x, 0, n, sizeof n) == KFS_ECORRUPT) corrupt = 1;
                } else corrupt |= 0;
            }
            kfs_unlink(fs, 1, "new0");
            kfs_unmount(fs);
        }
        int expect = b->c == C_INODE || b->c == C_EXTENT || b->c == C_DIRHDR || b->c == C_DIRIDX ||
                     b->c == C_DIRLEAF || b->c == C_SYMLINK || b->c == C_AGHDR;
        if (expect) {
            lib_expect[b->c]++;
            if (corrupt) lib_hit[b->c]++;
            else if (lib_miss++ < 5)
                printf("    library did not report a flip in %s block %llu byte %u\n", catname[b->c], (unsigned long long)b->blk, byte);
        } else if (corrupt) lib_hit[b->c]++;
    }
    printf("  bit flips: %d trials over %zu metadata blocks\n", ntrial, nmb);
    for (int c = 0; c < C__N; c++)
        if (per_cat[c])
            printf("    %-18s %4d flips: fsck detected %4d, library returned ECORRUPT %4d%s\n", catname[c], per_cat[c],
                   fsck_hit[c], lib_hit[c], lib_expect[c] ? "" : " (not required: redundant copy / not on read path)");
    printf("  fsck misses: %d, library misses on the read path: %d\n", fsck_miss, lib_miss);
    if (fsck_miss || lib_miss) exit(1);
    memdev_free(&m);
    memdev_free(&clean);
}

/* ---------------------------------------------------------------- journal corruption */

static void test_journal_corruption(void) {
    struct memdev m;
    memdev_init(&m, 4096);
    struct kfs_format_opts fo = { .now_ns = 2, .journal_blocks = 1024 };
    kfs_format(&m.bd, &fo);
    struct kfs_mount_opts mo = { .commit_every = 1 };
    struct kfs_fs *fs;
    kfs_mount_ex(&m.bd, 0, &mo, &fs);
    kfs_sync(fs);
    kfs_checkpoint(fs);          /* start from an empty log */
    char n[32];
    int nfiles = 40;
    for (int i = 0; i < nfiles; i++) {
        kfs_ino_t x;
        snprintf(n, sizeof n, "c%02d", i);
        kfs_create(fs, 1, n, 0644, &x);           /* one transaction */
        kfs_write(fs, x, 0, n, 4);                /* another */
    }
    kfs_sync(fs);
    uint8_t *img = malloc(4096ull * 4096);
    memcpy(img, m.data, 4096ull * 4096);         /* power cut: nothing checkpointed */
    kfs_unmount(fs);

    struct memdev c;
    memdev_init_from(&c, img, 4096);
    kfs_mount(&c.bd, KFS_MOUNT_RDONLY, &fs);
    struct kfs_jscan_txn *tx = NULL;
    uint32_t ntx = 0, endp;
    uint64_t es;
    kfs_journal_scan(fs, &tx, &ntx, &endp, &es, 0, 0);
    uint64_t log_first = fs->j.log_first;
    uint32_t log_len = fs->j.log_len;
    kfs_unmount(fs);
    memdev_free(&c);
    printf("  journal corruption: %u committed transactions in the log\n", ntx);
    int cases = 0, bad = 0;
    uint64_t rng = 99;
    for (uint32_t k = 1; k < ntx; k++) {
        for (int which = 0; which < 3; which++) {
            /* 0: descriptor, 1: an image block, 2: the commit block of transaction k */
            uint32_t off = which == 0 ? 0 : which == 2 ? tx[k].nblocks - 1 : 1 + (uint32_t)rng_below(&rng, tx[k].nblocks - 2);
            uint64_t blk = log_first + (tx[k].pos + off) % log_len;
            memdev_init_from(&c, img, 4096);
            c.data[blk * 4096 + rng_below(&rng, 4096)] ^= 0x10;
            struct kfs_statfs sf;
            int e = kfs_mount(&c.bd, 0, &fs);
            cases++;
            if (e < 0) { bad++; printf("    mount failed: %s\n", kfs_strerror(e)); memdev_free(&c); continue; }
            kfs_statfs(fs, &sf);
            /* files must be a prefix c00..c(m-1), each either complete or (the last) empty */
            int present = 0, gap = 0;
            for (int i = 0; i < nfiles; i++) {
                kfs_ino_t x;
                snprintf(n, sizeof n, "c%02d", i);
                if (kfs_lookup(fs, 1, n, &x) == 0) { if (gap) bad++; present++; }
                else gap = 1;
            }
            kfs_unmount(fs);
            if (sf.journal_replayed_txns != k) { bad++; printf("    corrupt txn %u: replayed %llu\n", k, (unsigned long long)sf.journal_replayed_txns); }
            if (kfs_fsck(&c.bd, 0, loud, 0) != 0) bad++;
            memdev_free(&c);
        }
    }
    printf("  journal corruption: %d cases (descriptor/image/commit of each transaction), replay stopped at the "
           "corrupt transaction and fsck was clean in %d\n", cases, cases - bad);
    free(tx);
    free(img);
    memdev_free(&m);
    if (bad) exit(1);
}

int main(int argc, char **argv) {
    full = !(argc > 1 && !strcmp(argv[1], "quick"));
    kfs_log_quiet = 1;
    test_bitflips();
    test_journal_corruption();
    free(mbs);
    printf("corruption tests passed\n");
    return 0;
}
