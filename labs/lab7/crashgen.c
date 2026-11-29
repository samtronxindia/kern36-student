/* k36fs-crashgen - make crashed K36FS images for lab 7, and the expected result of
 * recovering each one.
 *
 *   k36fs-crashgen DIR [NAME...]      all scenarios (or only NAME...) into DIR
 *   k36fs-crashgen -r SEED DIR N      N random crash points (hidden tests)
 *
 * For each scenario it writes
 *   DIR/NAME.img        the disk as it was at the moment of the "crash"
 *   DIR/NAME.expected   that disk after the REFERENCE recovery (kfs_journal_replay_only,
 *                       prebuilt in the student tree)
 *   DIR/NAME.info       what the reference did: its scan (committed transactions, where and
 *                       why it stopped) and every replay decision ("R seq target pos" =
 *                       written, "S seq target revoker pos" = skipped because revoked later)
 *
 * How a crash is made: the volume lives in memory (fs/k36fs/tests/memdev.c). After mount,
 * a snapshot is taken and every later block write is recorded. The workload runs (creating,
 * writing, deleting files, with kfs_sync = commit at chosen points; checkpoints happen when
 * the log fills up or when the scenario asks). The crashed disk is the snapshot plus the
 * first K recorded writes; some scenarios then damage one block (a torn write). Nothing is
 * ever written after the crash, exactly like a power cut. */
#include "kfs_internal.h"
#include "memdev.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NBLK 1024                  /* 4 MiB volumes */

struct wrec { uint64_t blk; uint8_t data[KFS_BS]; };
static struct wrec *recs;
static size_t nrecs, caprecs;
static int recording;

static void on_write(struct memdev *m, uint64_t blk, uint32_t count, const void *buf, void *ctx) {
    (void)m; (void)ctx;
    if (!recording) return;
    for (uint32_t i = 0; i < count; i++) {
        if (nrecs == caprecs) {
            caprecs = caprecs ? caprecs * 2 : 1024;
            recs = realloc(recs, caprecs * sizeof *recs);
            if (!recs) { perror("realloc"); exit(1); }
        }
        recs[nrecs].blk = blk + i;
        memcpy(recs[nrecs].data, (const uint8_t *)buf + (size_t)i * KFS_BS, KFS_BS);
        nrecs++;
    }
}

static struct memdev dev;
static struct kfs_fs *fs;
static uint8_t *base;
static uint64_t nblk;
static uint64_t rng = 12345;
static uint64_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }

static void die(const char *what, int r) { fprintf(stderr, "k36fs-crashgen: %s: %d\n", what, r); exit(1); }

static void start_ex(uint64_t blocks, uint32_t journal, uint64_t inodes) {
    nblk = blocks;
    if (memdev_init(&dev, blocks) < 0) die("memdev", -1);
    uint8_t uuid[16];
    for (int i = 0; i < 16; i++) uuid[i] = (uint8_t)(0x36 + i * 7);
    struct kfs_format_opts fo = { "lab7", journal, inodes, uuid, 1700000000000000000ull };
    int r = kfs_format(&dev.bd, &fo);
    if (r < 0) die("format", r);
    struct kfs_mount_opts mo = { 0, 100000 };
    if ((r = kfs_mount_ex(&dev.bd, 0, &mo, &fs)) < 0) die("mount", r);
    base = malloc(blocks * KFS_BS);
    memcpy(base, dev.data, blocks * KFS_BS);
    nrecs = 0;
    dev.on_write = on_write;
    recording = 1;
}

static void start(uint64_t blocks, uint32_t journal) { start_ex(blocks, journal, 0); }

static void sync_fs(void) { int r = kfs_sync(fs); if (r < 0) die("sync", r); }
static void checkpoint(void) { int r = kfs_checkpoint(fs); if (r < 0) die("checkpoint", r); }

static kfs_ino_t mkfile(kfs_ino_t dir, const char *name, size_t bytes, int fill) {
    kfs_ino_t ino;
    int r = kfs_create(fs, dir, name, 0644, &ino);
    if (r < 0) die(name, r);
    static uint8_t buf[65536];
    memset(buf, fill, sizeof buf);
    for (size_t off = 0; off < bytes; off += sizeof buf) {
        size_t n = bytes - off < sizeof buf ? bytes - off : sizeof buf;
        if (kfs_write(fs, ino, off, buf, n) < 0) die("write", -1);
    }
    return ino;
}

/* ---- the crashed image: snapshot + the first k recorded writes ------------------------ */

static uint8_t *crashed(size_t k) {
    uint8_t *img = malloc(nblk * KFS_BS);
    memcpy(img, base, nblk * KFS_BS);
    for (size_t i = 0; i < k && i < nrecs; i++) memcpy(img + recs[i].blk * KFS_BS, recs[i].data, KFS_BS);
    return img;
}

static int is_log(uint64_t blk) { return blk >= fs->j.log_first && blk < fs->j.log_first + fs->j.log_len; }
static uint32_t magic_of(const uint8_t *b) { return ((const struct kfs_bhdr *)b)->magic; }

/* index of the last recorded write of a journal record with this magic (or nrecs) */
static size_t last_rec(uint32_t magic, int nth_from_end) {
    for (size_t i = nrecs; i-- > 0;)
        if (is_log(recs[i].blk) && magic_of(recs[i].data) == magic && nth_from_end-- == 0) return i;
    return nrecs;
}

/* ---- output -------------------------------------------------------------------------- */

static FILE *info;
static void trace(uint64_t seq, uint64_t target, uint64_t revoked_by, uint32_t pos) {
    if (revoked_by) fprintf(info, "S %llu %llu %llu %u\n", (unsigned long long)seq, (unsigned long long)target,
                            (unsigned long long)revoked_by, pos);
    else fprintf(info, "R %llu %llu %u\n", (unsigned long long)seq, (unsigned long long)target, pos);
}

static void save(const char *dir, const char *name, uint8_t *img, const char *what) {
    char path[512];
    snprintf(path, sizeof path, "%s/%s.img", dir, name);
    FILE *f = fopen(path, "wb");
    if (!f || fwrite(img, KFS_BS, nblk, f) != nblk) die(path, -1);
    fclose(f);
    /* the reference recovery on a copy */
    struct memdev m;
    memdev_init_from(&m, img, nblk);
    snprintf(path, sizeof path, "%s/%s.info", dir, name);
    info = fopen(path, "w");
    fprintf(info, "scenario %s: %s\n", name, what);
    char why[8192];
    kfs_replay_trace = trace;
    int r = kfs_journal_replay_only(&m.bd, why, sizeof why);
    kfs_replay_trace = NULL;
    fprintf(info, "%sreplayed %d\n", why, r);
    fclose(info);
    if (r < 0) die("reference recovery", r);
    snprintf(path, sizeof path, "%s/%s.expected", dir, name);
    f = fopen(path, "wb");
    if (!f || fwrite(m.data, KFS_BS, nblk, f) != nblk) die(path, -1);
    fclose(f);
    printf("%-16s %4zu writes recorded, reference replays %d transaction(s): %s\n", name, nrecs, r, what);
    memdev_free(&m);
    free(img);
}

static void finish(void) {
    recording = 0;
    dev.on_write = NULL;
    kfs_unmount(fs);          /* only to free memory: the images were taken before */
    fs = NULL;
    memdev_free(&dev);
    free(base);
}

/* ---- scenarios ------------------------------------------------------------------------- */

static void workload_small(int txns) {
    kfs_ino_t d;
    int r = kfs_mkdir(fs, KFS_ROOT_INO, "docs", 0755, &d);
    if (r < 0) die("mkdir", r);
    for (int i = 0; i < txns; i++) {
        char name[32];
        snprintf(name, sizeof name, "file%02d", i);
        mkfile(d, name, 3000 + (size_t)i * 1500, 'a' + i);
        sync_fs();                                    /* one committed transaction */
    }
}

static void s_clean(const char *dir) {
    start(NBLK, 256);
    workload_small(3);
    recording = 0;
    int r = kfs_unmount(fs);                          /* clean: checkpointed, journal empty */
    if (r < 0) die("unmount", r);
    uint8_t *img = malloc(nblk * KFS_BS);
    memcpy(img, dev.data, nblk * KFS_BS);
    save(dir, "clean", img, "cleanly unmounted: the journal is empty, nothing to replay");
    memdev_free(&dev);
    free(base);
}

static void s_one(const char *dir) {
    start(NBLK, 256);
    kfs_ino_t d;
    kfs_mkdir(fs, KFS_ROOT_INO, "home", 0755, &d);
    mkfile(d, "notes.txt", 10000, 'n');
    sync_fs();
    save(dir, "one-txn", crashed(nrecs), "one committed transaction, never checkpointed");
    finish();
}

static void s_many(const char *dir) {
    start(NBLK, 256);
    workload_small(10);
    save(dir, "many-txns", crashed(nrecs), "10 committed transactions; the same blocks (bitmaps, inode table, directory) change in several of them, so ORDER matters");
    finish();
}

static void s_torn_commit(const char *dir) {
    start(NBLK, 256);
    workload_small(6);
    size_t k = last_rec(KFS_MAGIC_JCOMMIT, 0);
    save(dir, "no-commit", crashed(k), "the crash came just before the last commit block was written: the last transaction is not committed");
    uint8_t *img = crashed(nrecs);
    img[recs[k].blk * KFS_BS + 2048] ^= 0x5A;          /* the second half of the sector "torn" */
    save(dir, "torn-commit", img, "the last commit block was torn (bad checksum): the last transaction is not committed");
    finish();
}

/* Recompute the whole-transaction CRC (and the commit block's header checksum) of the
 * transaction whose commit block is at log block `cblk` in img. */
static void fix_commit(uint8_t *img, uint64_t cblk) {
    struct kfs_djcommit *c = (struct kfs_djcommit *)(img + cblk * KFS_BS);
    uint32_t crc = fs->csum_seed, pos = (uint32_t)c->first_pos;
    for (uint32_t k = 0; k < c->nblocks; k++, pos = pos + 1 == fs->j.log_len ? 0 : pos + 1)
        crc = kfs_crc32c(crc, img + (fs->j.log_first + pos) * KFS_BS, KFS_BS);
    c->txn_crc = crc;
    c->h.csum = kfs_block_csum(fs->csum_seed, c);
}

static void s_bad_image(const char *dir) {
    start(NBLK, 256);
    workload_small(6);
    /* an image block of the second-to-last transaction: the last image write before its commit */
    size_t c = last_rec(KFS_MAGIC_JCOMMIT, 1), i = c;
    while (i > 0 && !(is_log(recs[i - 1].blk) && magic_of(recs[i - 1].data) != KFS_MAGIC_JREVOKE &&
                      magic_of(recs[i - 1].data) != KFS_MAGIC_JDESC)) i--;
    uint8_t *img = crashed(nrecs);
    if (i > 0) img[recs[i - 1].blk * KFS_BS + 100] ^= 0x01;
    fix_commit(img, recs[c].blk);   /* so that only the per-image checksum can tell */
    save(dir, "bad-image", img, "one image block of the second-to-last transaction does not match its descriptor "
         "checksum (the whole-transaction CRC was made to match): recovery must stop before that transaction, "
         "even though a later one is complete");
    finish();
}

/* The jsb claims that position P (holding transaction T2, still in the log from before) is
 * where transaction seq T2+50 would start: the old records there must be ignored. */
static void s_stale(const char *dir) {
    start(NBLK, 256);
    workload_small(4);
    uint8_t *img = crashed(nrecs);
    const struct kfs_djsuper *a = (void *)(img + fs->j.jsb_blk * KFS_BS), *b = (void *)(img + (fs->j.jsb_blk + 1) * KFS_BS);
    const struct kfs_djsuper *cur = a->generation > b->generation ? a : b;
    uint64_t gen = cur->generation + 1;
    /* the second transaction of the log: skip the first one's blocks via its commit */
    uint32_t pos = (uint32_t)cur->tail_pos, n = 0;
    uint64_t seq0 = cur->tail_seq;
    for (; n < fs->j.log_len; n++, pos = pos + 1 == fs->j.log_len ? 0 : pos + 1)
        if (magic_of(img + (fs->j.log_first + pos) * KFS_BS) == KFS_MAGIC_JCOMMIT) break;
    pos = pos + 1 == fs->j.log_len ? 0 : pos + 1;
    struct kfs_djsuper *w = (void *)(img + (fs->j.jsb_blk + (gen & 1)) * KFS_BS);
    memset(w, 0, KFS_BS);
    w->h.magic = KFS_MAGIC_JSUPER;
    w->h.blocknr = fs->j.jsb_blk + (gen & 1);
    w->version = KFS_VERSION;
    w->log_len = fs->j.log_len;
    w->log_first = fs->j.log_first;
    w->tail_pos = pos;
    w->tail_seq = seq0 + 51;
    w->generation = gen;
    w->h.csum = kfs_block_csum(fs->csum_seed, w);
    save(dir, "stale-records", img, "the journal superblock says transaction seq N starts at position P, but P still "
         "holds an OLDER complete transaction (seq < N): records must belong to the expected sequence number");
    finish();
}

static uint32_t log_pos(uint64_t blk) { return (uint32_t)(blk - fs->j.log_first); }
static uint8_t *log_block(uint8_t *img, uint32_t pos) { return img + (fs->j.log_first + pos % fs->j.log_len) * KFS_BS; }

/* The last transaction's body is a consistent remnant of an EARLIER transaction with the same
 * sequence number at the same place, and only its commit block is new. That happens: after a
 * crash whose recovery finds nothing committed, the kernel starts again at tail_seq, so the
 * next transaction reuses the number of the torn one and is written over its remnant; if
 * the disk then loses the new body but keeps the commit (a write cache that ignores
 * flushes), every record passes its own checks (owner, position, header checksum, image
 * checksum seeded with seq and target), and only the commit's whole-transaction CRC shows
 * that the body is not the one that was committed. Made here by changing one image of the
 * last transaction and its descriptor tag (with the descriptor's header checksum). */
static void s_stale_body(const char *dir) {
    start(NBLK, 256);
    workload_small(4);
    uint8_t *img = crashed(nrecs);
    size_t c = last_rec(KFS_MAGIC_JCOMMIT, 0), i = c;
    while (i > 0 && !(is_log(recs[i - 1].blk) && magic_of(recs[i - 1].data) != KFS_MAGIC_JREVOKE &&
                      magic_of(recs[i - 1].data) != KFS_MAGIC_JDESC)) i--;
    if (i == 0) die("stale-body: no image", -1);
    uint32_t ipos = log_pos(recs[i - 1].blk), dpos = ipos;
    uint64_t seq = ((const struct kfs_bhdr *)recs[c].data)->owner;
    do { dpos = dpos ? dpos - 1 : fs->j.log_len - 1; }
    while (!(magic_of(log_block(img, dpos)) == KFS_MAGIC_JDESC &&
             ((const struct kfs_bhdr *)log_block(img, dpos))->owner == seq));
    struct kfs_djdesc *d = (struct kfs_djdesc *)log_block(img, dpos);
    uint32_t k = (ipos + fs->j.log_len - dpos - 1) % fs->j.log_len;
    uint8_t *im = log_block(img, ipos);
    im[100] ^= 0x01;                                   /* the "older" contents of that block */
    uint32_t cs = kfs_crc32c(fs->csum_seed, &seq, 8);
    cs = kfs_crc32c(cs, &d->tags[k].target, 8);
    d->tags[k].csum = kfs_crc32c(cs, im, KFS_BS);      /* ... and a tag that matches it */
    d->h.csum = kfs_block_csum(fs->csum_seed, d);
    save(dir, "stale-body", img, "the last transaction's descriptor and images are a consistent remnant of an "
         "earlier transaction with the same sequence number, under a newer commit block: every record passes "
         "its own checks, only the whole-transaction CRC in the commit block does not match");
    finish();
}

/* After a checkpoint the tail points at position P with sequence N, and nothing was written
 * there since. P still holds a transaction of an older round of the log that had no block
 * images, only a revoke record (kfs_commit writes such a transaction when a handle only
 * freed blocks): REVOKE(S) at P, COMMIT(S) at P + 1, S < N. Both records are where they
 * belong, with valid checksums, the commit's length, first position and whole-transaction
 * CRC all match; only owner == N says they are not part of this journal. */
static void s_stale_revoke(const char *dir) {
    start(NBLK, 256);
    workload_small(3);
    checkpoint();
    uint8_t *img = crashed(nrecs);
    const struct kfs_djsuper *a = (void *)(img + fs->j.jsb_blk * KFS_BS), *b = (void *)(img + (fs->j.jsb_blk + 1) * KFS_BS);
    const struct kfs_djsuper *cur = a->generation > b->generation ? a : b;
    uint32_t p = (uint32_t)cur->tail_pos;
    uint64_t old = cur->tail_seq > 3 ? cur->tail_seq - 3 : 1;
    struct kfs_djrevoke *rv = (struct kfs_djrevoke *)log_block(img, p);
    memset(rv, 0, KFS_BS);
    rv->h.magic = KFS_MAGIC_JREVOKE;
    rv->h.blocknr = fs->j.log_first + p;
    rv->h.owner = old;
    rv->h.seq = old;
    rv->count = 1;
    rv->blocks[0] = fs->j.log_first + fs->j.log_len + 40;   /* some block past the journal */
    rv->h.csum = kfs_block_csum(fs->csum_seed, rv);
    uint32_t p1 = p + 1 == fs->j.log_len ? 0 : p + 1;
    struct kfs_djcommit *cm = (struct kfs_djcommit *)log_block(img, p1);
    memset(cm, 0, KFS_BS);
    cm->h.magic = KFS_MAGIC_JCOMMIT;
    cm->h.blocknr = fs->j.log_first + p1;
    cm->h.owner = old;
    cm->h.seq = old;
    cm->nblocks = 1;
    cm->txn_crc = kfs_crc32c(fs->csum_seed, rv, KFS_BS);
    cm->commit_time_ns = 1700000000000000000ull;
    cm->first_pos = p;
    cm->h.csum = kfs_block_csum(fs->csum_seed, cm);
    save(dir, "stale-revoke", img, "the tail position holds a complete, consistent transaction of an OLDER round "
         "of the log (a revoke record and its commit, sequence number below the journal superblock's): only the "
         "owner (sequence number) check rejects it, so there is nothing to replay");
    finish();
}

static void s_revoke(const char *dir) {
    start(4096, 1024);                                 /* a log big enough to hold it all */
    kfs_ino_t d, big;
    kfs_mkdir(fs, KFS_ROOT_INO, "tmp", 0755, &d);
    for (int i = 0; i < 180; i++) {                    /* a big directory: many directory blocks */
        char name[160];
        snprintf(name, sizeof name, "a-rather-long-file-name-that-fills-directory-blocks-quickly-"
                 "so-that-the-directory-needs-several-of-them-number-%04d", i);
        kfs_ino_t f;
        int r = kfs_create(fs, d, name, 0644, &f);
        if (r < 0) die("create", r);
        if (i % 60 == 59) sync_fs();
    }
    sync_fs();
    for (int i = 0; i < 180; i++) {                    /* delete it all: its blocks are revoked */
        char name[160];
        snprintf(name, sizeof name, "a-rather-long-file-name-that-fills-directory-blocks-quickly-"
                 "so-that-the-directory-needs-several-of-them-number-%04d", i);
        if (kfs_unlink(fs, d, name) < 0) die("unlink", -1);
        if (i % 60 == 59) sync_fs();
    }
    if (kfs_rmdir(fs, KFS_ROOT_INO, "tmp") < 0) die("rmdir", -1);
    sync_fs();
    big = mkfile(KFS_ROOT_INO, "data.bin", 2048 * 1024, 'D');   /* file data reuses the blocks */
    (void)big;
    sync_fs();
    save(dir, "revoke", crashed(nrecs), "directory blocks logged, then freed (revoked) and reused for file data: replaying the old images would destroy the data");
    finish();
}

static void s_revoke_reuse(const char *dir) {
    start(4096, 1024);
    kfs_ino_t d, d2;
    kfs_mkdir(fs, KFS_ROOT_INO, "old", 0755, &d);
    char name[160];
    for (int i = 0; i < 120; i++) {
        snprintf(name, sizeof name, "%0120d", i);
        kfs_ino_t f;
        if (kfs_create(fs, d, name, 0644, &f) < 0) die("create", -1);
    }
    sync_fs();
    for (int i = 0; i < 120; i++) {
        snprintf(name, sizeof name, "%0120d", i);
        if (kfs_unlink(fs, d, name) < 0) die("unlink", -1);
    }
    kfs_rmdir(fs, KFS_ROOT_INO, "old");
    sync_fs();                                         /* the old directory blocks are revoked */
    kfs_mkdir(fs, KFS_ROOT_INO, "new", 0755, &d2);    /* ... and reused as directory blocks */
    for (int i = 0; i < 120; i++) {
        snprintf(name, sizeof name, "%0119dx", i);
        kfs_ino_t f;
        if (kfs_create(fs, d2, name, 0644, &f) < 0) die("create", -1);
    }
    sync_fs();
    save(dir, "revoke-reuse", crashed(nrecs), "blocks revoked in one transaction and logged again as metadata in a "
         "LATER one: only images OLDER than the revoke are skipped, the newer ones must be replayed");
    finish();
}

static void s_wrap(const char *dir) {
    start(NBLK, 256);
    kfs_ino_t d;
    kfs_mkdir(fs, KFS_ROOT_INO, "w", 0755, &d);
    int i = 0, wrapped = 0;
    uint32_t last_head = fs->j.head;
    for (; i < 400 && wrapped < 3; i++) {
        char name[32];
        snprintf(name, sizeof name, "f%03d", i);
        mkfile(d, name, 2000, 'w');
        sync_fs();
        if (fs->j.head < last_head) wrapped++;
        last_head = fs->j.head;
        if (!wrapped && i % 4 == 3) checkpoint();      /* move the tail along */
    }
    printf("wrap: tail %u head %u (log %u), %d txns\n", fs->j.tail, fs->j.head, fs->j.log_len, i);
    save(dir, "wrap", crashed(nrecs), "the live part of the log wraps around the end of the circular log; old transactions of earlier rounds remain after it");
    finish();
}

static void s_jsb(const char *dir) {
    start(NBLK, 256);
    workload_small(4);
    checkpoint();                                      /* new jsb generation */
    kfs_ino_t d;
    kfs_lookup(fs, KFS_ROOT_INO, "docs", &d);
    mkfile(d, "after1", 5000, 'x');
    sync_fs();
    mkfile(d, "after2", 5000, 'y');
    sync_fs();
    uint8_t *img = crashed(nrecs);
    /* damage the NEWER journal superblock copy */
    const struct kfs_djsuper *a = (void *)(img + fs->j.jsb_blk * KFS_BS), *b = (void *)(img + (fs->j.jsb_blk + 1) * KFS_BS);
    uint64_t newer = a->generation > b->generation ? fs->j.jsb_blk : fs->j.jsb_blk + 1;
    img[newer * KFS_BS + 0x40] ^= 0xFF;
    save(dir, "jsb-torn", img, "the newer journal superblock copy is damaged: recovery starts from the older copy (replaying already checkpointed transactions again is harmless)");
    img = crashed(nrecs);
    save(dir, "jsb-newest", img, "both journal superblock copies are valid: the one with the higher generation must be used");
    finish();
}

static void s_checkpointed(const char *dir) {
    start(NBLK, 256);
    workload_small(3);
    checkpoint();
    save(dir, "checkpointed", crashed(nrecs), "crash right after a checkpoint: the log holds only old, already checkpointed transactions with lower sequence numbers");
    finish();
}

static void s_big(const char *dir) {
    start_ex(8192, 2048, 4096);
    kfs_ino_t d;
    kfs_mkdir(fs, KFS_ROOT_INO, "big", 0755, &d);
    for (int i = 0; i < 4000; i++) {
        char name[64];
        snprintf(name, sizeof name, "e%05d", i);
        kfs_ino_t f;
        int r = kfs_create(fs, d, name, 0600, &f);
        if (r < 0) die("create (big)", r);
    }
    sync_fs();
    save(dir, "big-txn", crashed(nrecs), "transactions with more than 253 blocks: several descriptor blocks each");
    finish();
}

/* hidden: random workloads cut at random write boundaries, sometimes with a torn block */
static void s_random(const char *dir, int n) {
    for (int t = 0; t < n; t++) {
        start(NBLK, 256);
        kfs_ino_t d;
        kfs_mkdir(fs, KFS_ROOT_INO, "r", 0755, &d);
        int ops = 20 + (int)(rnd() % 60);
        for (int i = 0; i < ops; i++) {
            char name[32];
            snprintf(name, sizeof name, "n%d", (int)(rnd() % 40));
            kfs_ino_t f;
            switch (rnd() % 4) {
            case 0: case 1:
                if (kfs_lookup(fs, d, name, &f) < 0) mkfile(d, name, (size_t)(rnd() % 40000), (int)rnd());
                break;
            case 2: kfs_unlink(fs, d, name); break;
            case 3: if (kfs_lookup(fs, d, name, &f) == 0) kfs_truncate(fs, f, rnd() % 10000); break;
            }
            if (rnd() % 3 == 0) sync_fs();
            if (rnd() % 17 == 0) { sync_fs(); checkpoint(); }
        }
        sync_fs();
        size_t k = nrecs ? (size_t)(rnd() % (nrecs + 1)) : 0;
        uint8_t *img = crashed(k);
        if (k < nrecs && rnd() % 2) {                  /* a torn write: half of the next block */
            memcpy(img + recs[k].blk * KFS_BS, recs[k].data, KFS_BS / 2);
        }
        char name[32];
        snprintf(name, sizeof name, "random%02d", t);
        save(dir, name, img, "random workload, crash at a random point (maybe a torn block)");
        finish();
    }
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc == 5 && !strcmp(argv[1], "-r")) {
        rng = strtoull(argv[2], NULL, 0) | 1;
        s_random(argv[3], atoi(argv[4]));
        return 0;
    }
    if (argc < 2) { fprintf(stderr, "usage: k36fs-crashgen DIR [NAME...] | -r SEED DIR N\n"); return 2; }
    static const struct { const char *name; void (*fn)(const char *); } all[] = {
        { "clean", s_clean }, { "one-txn", s_one }, { "many-txns", s_many }, { "torn-commit", s_torn_commit },
        { "bad-image", s_bad_image }, { "stale-records", s_stale }, { "revoke", s_revoke },
        { "revoke-reuse", s_revoke_reuse }, { "wrap", s_wrap }, { "jsb", s_jsb },
        { "checkpointed", s_checkpointed }, { "big-txn", s_big },
        { "stale-body", s_stale_body }, { "stale-revoke", s_stale_revoke },
    };
    for (unsigned i = 0; i < sizeof all / sizeof all[0]; i++) {
        int want = argc == 2;
        for (int a = 2; a < argc; a++) if (!strcmp(argv[a], all[i].name)) want = 1;
        if (want) all[i].fn(argv[1]);
    }
    return 0;
}
