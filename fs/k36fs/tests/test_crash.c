/* Crash-consistency harness.
 *
 * The workload runs on a memory device whose every write and flush is observed. The harness
 * keeps two images: the DURABLE image (everything up to the last flush) and the list of
 * PENDING writes since that flush. A real device may lose or reorder any pending write, and
 * may tear a 4 KiB write at 512-byte sector granularity. At every write boundary (after each
 * device write) the harness builds crash images:
 *     durable + all pending            (crash right after this write)
 *     durable + random subsets         (reordering / dropped writes), some sectors torn
 * and, after every flush, the durable image alone. Each crash image is then
 *     1. mounted read-only (journal replayed in memory) and compared with the model (some
 *        of the time), then mounted read-write (replay to disk + orphan cleanup), unmounted,
 *     2. checked with fsck: must be clean,
 *     3. mounted read-only and compared with the model: it must equal model state S_k for
 *        some k between the last completed kfs_sync and the operation in progress (so every
 *        operation is atomic and synced operations are durable). File bytes may also come
 *        from later in-place overwrites (not atomic in ordered mode, like ext4), but never
 *        from anywhere else: the device was pre-filled with a marker pattern, and stale
 *        marker data showing up in a file is reported separately.
 * After each successful kfs_sync the durable image alone must equal S_sync exactly.
 */
#include "memdev.h"
#include "model.h"
#include "kfs_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define NBLOCKS 2048u

struct pend { uint64_t blk; uint8_t *data; };

static struct {
    uint8_t *base;               /* durable image */
    struct pend *p;
    size_t np, capp;
    uint8_t *img;                /* crash image under construction */
    struct memdev cdev;          /* device over img for the checker */
    struct mstate *S;            /* S[0..nS): states k_sync .. k_sync+nS-1 */
    size_t nS, capS;
    uint64_t k_sync;
    struct mop *ops;             /* ops[j] turns S[j] into S[j+1] (same indexing as S) */
    size_t nops, capops;
    int enabled;
    uint64_t rng;
    int subsets;                 /* random subsets per boundary */
    uint32_t every;              /* check every Nth boundary */
    /* stats */
    uint64_t boundaries, checked_boundaries, images, torn_images, ro_checks, sync_checks;
    uint64_t failures;
    uint64_t ops_total_wl, ops_total;
    const char *workload;
} H;

static void reportf(void *c, const char *m) { (void)c; printf("      fsck: %s\n", m); }

static uint64_t kmax(void) { return H.k_sync + H.nS - 1; }

/* Verify the image in H.img. Returns 0 or -1 (and prints why). */
static int check_image(const char *what, uint64_t kmin, uint64_t kmx, int ro_first) {
    char why[600] = "", why2[600] = "";
    struct kfs_fs *fs;
    int e;
    H.images++;
    memcpy(H.cdev.data, H.img, (size_t)NBLOCKS * 4096);
    if (ro_first) {
        H.ro_checks++;
        /* fsck straight on the unclean image (before any recovery) must be clean too */
        int p0 = kfs_fsck(&H.cdev.bd, 0, reportf, 0);
        if (p0 != 0) { snprintf(why, sizeof why, "fsck of the unrecovered image reported %d problem(s)", p0); goto fail; }
        if ((e = kfs_mount(&H.cdev.bd, KFS_MOUNT_RDONLY, &fs)) < 0) {
            snprintf(why, sizeof why, "read-only mount failed: %s", kfs_strerror(e));
            goto fail;
        }
        int ok = 0;
        for (uint64_t k = kmx + 1; k-- > kmin && !ok;) {
            const struct mstate *s = &H.S[k - H.k_sync];
            if (model_compare(fs, s, H.ops + (k - H.k_sync), H.nops - (size_t)(k - H.k_sync), why2, sizeof why2) == 0) ok = 1;
            else if (k == kmx) snprintf(why, sizeof why, "RO replay: no model state matches (vs newest: %s)", why2);
        }
        kfs_unmount(fs);
        if (!ok) goto fail;
    }
    if ((e = kfs_mount(&H.cdev.bd, 0, &fs)) < 0) { snprintf(why, sizeof why, "mount failed: %s", kfs_strerror(e)); goto fail; }
    if ((e = kfs_unmount(fs)) < 0) { snprintf(why, sizeof why, "unmount failed: %s", kfs_strerror(e)); goto fail; }
    int p = kfs_fsck(&H.cdev.bd, 0, reportf, 0);
    if (p != 0) { snprintf(why, sizeof why, "fsck reported %d problem(s)", p); goto fail; }
    if ((e = kfs_mount(&H.cdev.bd, KFS_MOUNT_RDONLY, &fs)) < 0) { snprintf(why, sizeof why, "remount failed: %s", kfs_strerror(e)); goto fail; }
    int ok = 0;
    for (uint64_t k = kmx + 1; k-- > kmin && !ok;) {
        const struct mstate *s = &H.S[k - H.k_sync];
        if (model_compare(fs, s, H.ops + (k - H.k_sync), H.nops - (size_t)(k - H.k_sync), why2, sizeof why2) == 0) ok = 1;
        else if (k == kmx) snprintf(why, sizeof why, "no model state S_%llu..S_%llu matches (vs newest: %s)",
                                    (unsigned long long)kmin, (unsigned long long)kmx, why2);
    }
    kfs_unmount(fs);
    if (ok) return 0;
fail:
    H.failures++;
    printf("    FAIL [%s] %s at boundary %llu (ops %llu..%llu, %zu pending): %s\n", H.workload, what,
           (unsigned long long)H.boundaries, (unsigned long long)kmin, (unsigned long long)kmx, H.np, why);
    if (H.failures > 5) { printf("too many failures\n"); exit(1); }
    return -1;
}

/* Journal area of the crash volume: blocks 1..256 (both journal superblocks and the log). */
static int in_journal(uint64_t blk) { return blk >= 1 && blk < 1 + 256; }

/* Build durable + some pending writes. mode 0: all of them. Otherwise a subset, chosen to
 * stress different orderings:
 *   1  each write kept with probability 1/2
 *   2  each write kept with probability 7/8 (a few lost writes)
 *   3  every journal write kept, other writes kept with probability 1/2 (does the commit
 *      record ever become durable before the data or checkpoint writes it depends on?)
 *   4  all but one random write
 * A kept write is torn (random subset of its 512-byte sectors) with probability 1/8. */
static void apply_pending(uint8_t *img, int mode) {
    size_t skip = mode == 4 && H.np ? (size_t)rng_below(&H.rng, H.np) : (size_t)-1;
    for (size_t i = 0; i < H.np; i++) {
        int keep = 1;
        switch (mode) {
        case 1: keep = (int)(rng_next(&H.rng) & 1); break;
        case 2: keep = rng_below(&H.rng, 8) != 0; break;
        case 3: keep = in_journal(H.p[i].blk) || (rng_next(&H.rng) & 1); break;
        case 4: keep = i != skip; break;
        default: break;
        }
        if (!keep) continue;
        uint8_t *dst = img + H.p[i].blk * 4096;
        if (mode != 0 && rng_below(&H.rng, 8) == 0) {
            uint64_t mask = rng_next(&H.rng);
            for (int s = 0; s < 8; s++) if (mask & (1u << s)) memcpy(dst + s * 512, H.p[i].data + s * 512, 512);
            H.torn_images++;
        } else {
            memcpy(dst, H.p[i].data, 4096);
        }
    }
}

static void on_write(struct memdev *m, uint64_t blk, uint32_t count, const void *buf, void *ctx) {
    (void)m; (void)ctx;
    for (uint32_t i = 0; i < count; i++) {
        if (H.np == H.capp) { H.capp = H.capp ? H.capp * 2 : 256; H.p = realloc(H.p, sizeof(*H.p) * H.capp); }
        H.p[H.np].blk = blk + i;
        H.p[H.np].data = malloc(4096);
        memcpy(H.p[H.np].data, (const uint8_t *)buf + (size_t)i * 4096, 4096);
        H.np++;
    }
    if (!H.enabled) return;
    H.boundaries++;
    if (H.boundaries % H.every) return;
    H.checked_boundaries++;
    uint64_t kmn = H.k_sync, kmx = kmax();
    memcpy(H.img, H.base, (size_t)NBLOCKS * 4096);
    apply_pending(H.img, 0);
    if (check_image("prefix", kmn, kmx, H.boundaries % 4 == 0) < 0) return;
    for (int s = 0; s < H.subsets && H.np > 1; s++) {
        memcpy(H.img, H.base, (size_t)NBLOCKS * 4096);
        int mode = 1 + (int)((H.boundaries + (uint64_t)s) % 4);
        static const char *mname[] = { "", "random half of pending writes", "most pending writes",
                                       "journal writes + random others", "all but one pending write" };
        apply_pending(H.img, mode);
        if (check_image(mname[mode], kmn, kmx, 0) < 0) return;
    }
}

static void on_flush(struct memdev *m, void *ctx) {
    (void)m; (void)ctx;
    for (size_t i = 0; i < H.np; i++) {
        memcpy(H.base + H.p[i].blk * 4096, H.p[i].data, 4096);
        free(H.p[i].data);
    }
    H.np = 0;
}

static void push_state(const struct mstate *s) {
    if (H.nS == H.capS) { H.capS = H.capS ? H.capS * 2 : 32; H.S = realloc(H.S, sizeof(*H.S) * H.capS); }
    mstate_copy(&H.S[H.nS++], s);
}

static void push_op(const struct mop *op) {
    H.ops_total_wl++;
    H.ops_total++;
    if (H.nops == H.capops) { H.capops = H.capops ? H.capops * 2 : 32; H.ops = realloc(H.ops, sizeof(*H.ops) * H.capops); }
    H.ops[H.nops++] = *op;
}

/* kfs_sync completed: everything up to state `k` is durable. */
static void synced(uint64_t k) {
    size_t drop = (size_t)(k - H.k_sync);
    for (size_t i = 0; i < drop; i++) mstate_free(&H.S[i]);
    memmove(H.S, H.S + drop, sizeof(*H.S) * (H.nS - drop));
    H.nS -= drop;
    memmove(H.ops, H.ops + drop, sizeof(*H.ops) * (H.nops - drop));
    H.nops -= drop;
    H.k_sync = k;
    /* the durable image alone must already be exactly S_k */
    if (H.enabled) {
        H.sync_checks++;
        memcpy(H.img, H.base, (size_t)NBLOCKS * 4096);
        check_image("durable image after kfs_sync", k, k, 1);
    }
}

static void reset_oracle(void) {
    for (size_t i = 0; i < H.nS; i++) mstate_free(&H.S[i]);
    H.nS = 0;
    H.nops = 0;
    H.k_sync = 0;
    for (size_t i = 0; i < H.np; i++) free(H.p[i].data);
    H.np = 0;
}

/* One workload. script: NULL = random ops; otherwise a fixed scenario. */
static int run_workload(const char *name, uint64_t seed, int nops, uint32_t commit_every,
                        void (*script)(struct kfs_fs **fs, struct memdev *m, struct mstate *s, uint64_t *step)) {
    struct memdev m;
    memdev_init(&m, NBLOCKS);
    for (uint64_t o = 0; o < (uint64_t)NBLOCKS * 4096; o += 16) memcpy(m.data + o, stale_marker, 16);
    struct kfs_format_opts fo = { .label = "crash", .journal_blocks = 256, .now_ns = seed };
    struct kfs_format_ext fx = { .ag_blocks = 640 };
    if (kfs_format_ex(&m.bd, &fo, &fx) < 0) { printf("format failed\n"); return -1; }
    H.workload = name;
    H.rng = seed ^ 0xC0FFEE;
    reset_oracle();
    memcpy(H.base, m.data, (size_t)NBLOCKS * 4096);
    m.on_write = on_write;
    m.on_flush = on_flush;
    H.enabled = 1;
    uint64_t f0 = H.failures, b0 = H.boundaries, i0 = H.images;
    clock_t c0 = clock();
    H.ops_total_wl = 0;
    struct mstate s;
    mstate_init(&s, KFS_ROOT_INO);
    push_state(&s);
    struct kfs_mount_opts mo = { .cache_blocks = 512, .commit_every = commit_every };
    struct kfs_fs *fs;
    if (kfs_mount_ex(&m.bd, 0, &mo, &fs) < 0) { printf("mount failed\n"); return -1; }
    uint64_t rng = seed;
    char ob[200];
    if (script) {
        uint64_t step = 0;
        script(&fs, &m, &s, &step);
    } else {
        for (int i = 0; i < nops; i++) {
            struct mop op;
            model_gen(&s, &rng, &op, 1);
            if (op.kind == OP_REMOUNT) {
                push_op(&op);
                push_state(&s);
                if (kfs_unmount(fs) < 0 || kfs_mount_ex(&m.bd, 0, &mo, &fs) < 0) { printf("remount failed\n"); return -1; }
                continue;
            }
            struct mstate before;
            mstate_copy(&before, &s);
            int want = model_apply(&s, &op);
            push_op(&op);
            push_state(&s);                       /* S[i+1], candidate while the op runs */
            kfs_ino_t ni = 0;
            int got = fs_apply(fs, &before, &op, &ni);
            mstate_free(&before);
            if (op.new_ino && want == 0) { s.f[op.new_ino].fsino = ni; H.S[H.nS - 1].f[op.new_ino].fsino = ni; }
            if (got != want) {
                printf("    FAIL [%s] op %d %s returned %d, model %d\n", name, i, mop_str(&op, ob, sizeof ob), got, want);
                H.failures++;
                break;
            }
            if (op.kind == OP_SYNC) synced(kmax());
        }
    }
    kfs_unmount(fs);
    H.enabled = 0;
    mstate_free(&s);
    memdev_free(&m);
    printf("  %-38s %6llu ops %6llu write boundaries %7llu crash images  %llu failures  (%.0f s)\n", name,
           (unsigned long long)H.ops_total_wl, (unsigned long long)(H.boundaries - b0), (unsigned long long)(H.images - i0),
           (unsigned long long)(H.failures - f0), (double)(clock() - c0) / CLOCKS_PER_SEC);
    fflush(stdout);
    return 0;
}

/* ---------------------------------------------------------------- scripted scenarios */

static void sop(struct kfs_fs **fs, struct mstate *s, struct mop *op) {
    struct mstate before;
    mstate_copy(&before, s);
    int want = model_apply(s, op);
    push_op(op);
    push_state(s);
    kfs_ino_t ni = 0;
    int got = fs_apply(*fs, &before, op, &ni);
    mstate_free(&before);
    if (op->new_ino && want == 0) { s->f[op->new_ino].fsino = ni; H.S[H.nS - 1].f[op->new_ino].fsino = ni; }
    if (got != want) { printf("    FAIL scripted op returned %d, model %d\n", got, want); H.failures++; }
    if (op->kind == OP_SYNC) synced(kmax());
}

static uint32_t sname(struct kfs_fs **fs, struct mstate *s, enum mop_kind k, uint32_t dir, const char *name) {
    struct mop op = { .kind = k, .dir = dir, .id = 77 };
    snprintf(op.name, sizeof op.name, "%s", name);
    sop(fs, s, &op);
    return op.new_ino;
}
static void swrite(struct kfs_fs **fs, struct mstate *s, uint32_t ino, uint64_t off, uint64_t len, uint64_t id) {
    struct mop op = { .kind = OP_WRITE, .ino = ino, .off = off, .len = len, .id = id };
    sop(fs, s, &op);
}
static void ssimple(struct kfs_fs **fs, struct mstate *s, enum mop_kind k, uint32_t dir, const char *n, uint32_t dir2, const char *n2) {
    struct mop op = { .kind = k, .dir = dir, .dir2 = dir2, .id = 5 };
    snprintf(op.name, sizeof op.name, "%s", n);
    if (n2) snprintf(op.name2, sizeof op.name2, "%s", n2);
    sop(fs, s, &op);
}

/* Fragmented 300-block file (interleaved with another), then delete it: eviction needs
 * several handles and the orphan list; plus a big truncate and a directory move. */
static void script_fragdelete(struct kfs_fs **fs, struct memdev *m, struct mstate *s, uint64_t *step) {
    (void)m; (void)step;
    uint32_t d = sname(fs, s, OP_MKDIR, 1, "dir");
    uint32_t a = sname(fs, s, OP_CREATE, d, "a");
    uint32_t b = sname(fs, s, OP_CREATE, d, "b");
    H.enabled = 0;   /* building the fragmented layout is not the interesting part */
    for (int i = 0; i < 300; i++) { swrite(fs, s, a, (uint64_t)i * 4096, 4096, 1000 + (uint64_t)i); swrite(fs, s, b, (uint64_t)i * 1000, 1000, 5000 + (uint64_t)i); }
    ssimple(fs, s, OP_SYNC, 0, "", 0, 0);
    H.enabled = 1;
    struct mop t = { .kind = OP_TRUNC, .ino = b, .size = 1234 };
    sop(fs, s, &t);
    ssimple(fs, s, OP_UNLINK, d, "a", 0, 0);
    ssimple(fs, s, OP_SYNC, 0, "", 0, 0);
    uint32_t d2 = sname(fs, s, OP_MKDIR, 1, "other");
    ssimple(fs, s, OP_RENAME, d, "b", d2, "b2");
    ssimple(fs, s, OP_RENAME, 1, "dir", d2, "moved");
    ssimple(fs, s, OP_SYNC, 0, "", 0, 0);
}

/* Big directory: enough names to split leaves and double the index. */
static void script_bigdir(struct kfs_fs **fs, struct memdev *m, struct mstate *s, uint64_t *step) {
    (void)m; (void)step;
    uint32_t d = sname(fs, s, OP_MKDIR, 1, "big");
    char n[64];
    for (int i = 0; i < 400; i++) {
        snprintf(n, sizeof n, "entry-with-a-longish-name-%04d", i);
        sname(fs, s, OP_CREATE, d, n);
        if (i % 97 == 0) ssimple(fs, s, OP_SYNC, 0, "", 0, 0);
    }
    for (int i = 0; i < 400; i += 3) {
        snprintf(n, sizeof n, "entry-with-a-longish-name-%04d", i);
        ssimple(fs, s, OP_UNLINK, d, n, 0, 0);
    }
    ssimple(fs, s, OP_SYNC, 0, "", 0, 0);
}

/* Free lots of journalled metadata (directory blocks, extent nodes), then immediately reuse
 * the space for file data while the transactions that logged the old metadata are still in
 * the journal: replay must not write the stale images over the new data (revoke records). */
static void script_reuse(struct kfs_fs **fs, struct memdev *m, struct mstate *s, uint64_t *step) {
    (void)m; (void)step;
    char n[64];
    uint32_t d = sname(fs, s, OP_MKDIR, 1, "d");
    H.enabled = 0;
    for (int i = 0; i < 150; i++) {
        snprintf(n, sizeof n, "a-rather-long-file-name-to-fill-leaves-%03d", i);
        sname(fs, s, OP_CREATE, d, n);
    }
    uint32_t f = sname(fs, s, OP_CREATE, 1, "frag");
    uint32_t g = sname(fs, s, OP_CREATE, 1, "pad");
    for (int i = 0; i < 200; i++) { swrite(fs, s, f, (uint64_t)i * 4096, 4096, 300 + (uint64_t)i); swrite(fs, s, g, (uint64_t)i * 4096, 4096, 900 + (uint64_t)i); }
    ssimple(fs, s, OP_SYNC, 0, "", 0, 0);
    for (int i = 0; i < 150; i++) {
        snprintf(n, sizeof n, "a-rather-long-file-name-to-fill-leaves-%03d", i);
        ssimple(fs, s, OP_UNLINK, d, n, 0, 0);
    }
    ssimple(fs, s, OP_RMDIR, 1, "d", 0, 0);
    ssimple(fs, s, OP_UNLINK, 1, "frag", 0, 0);
    ssimple(fs, s, OP_UNLINK, 1, "pad", 0, 0);
    ssimple(fs, s, OP_SYNC, 0, "", 0, 0);
    H.enabled = 1;
    uint32_t h = sname(fs, s, OP_CREATE, 1, "new");
    for (int i = 0; i < 6; i++) {
        swrite(fs, s, h, (uint64_t)i * 200000, 200000, 4242 + (uint64_t)i);
        ssimple(fs, s, OP_SYNC, 0, "", 0, 0);
    }
}

int main(int argc, char **argv) {
    int full = !(argc > 1 && !strcmp(argv[1], "quick"));
    kfs_log_quiet = 1;
    H.base = malloc((size_t)NBLOCKS * 4096);
    H.img = malloc((size_t)NBLOCKS * 4096);
    memdev_init(&H.cdev, NBLOCKS);
    clock_t t0 = clock();
    printf("crash harness: %u-block volume, journal 256 blocks, AGs of 640 blocks\n", NBLOCKS);

    H.subsets = full ? 2 : 1;
    H.every = 1;
    run_workload("scripted: fragmented delete", 1, 0, 8, script_fragdelete);
    run_workload("scripted: free + reuse (revoke)", 3, 0, 1, script_reuse);
    H.every = full ? 2 : 3;
    run_workload("scripted: big directory", 2, 0, 16, script_bigdir);
    int nrand = full ? 8 : 2, nops = full ? 400 : 150;
    if (argc > 2) nrand = atoi(argv[2]);   /* more seeds for long soak runs */
    for (int k = 0; k < nrand; k++) {
        char nm[64];
        uint32_t ce = (uint32_t[]){1, 4, 32}[k % 3];
        snprintf(nm, sizeof nm, "random seed %d (commit every %u)", k, ce);
        H.every = full ? 1 : 4;
        run_workload(nm, 0xABCDEF01ull + (uint64_t)k * 104729, nops, ce, NULL);
    }
    printf("crash test: %llu write boundaries (%llu checked), %llu crash images (%llu torn block writes, "
           "%llu also via fsck + read-only replay before recovery, %llu post-sync durability checks), %llu failures, %.1f s\n",
           (unsigned long long)H.boundaries, (unsigned long long)H.checked_boundaries, (unsigned long long)H.images,
           (unsigned long long)H.torn_images, (unsigned long long)H.ro_checks, (unsigned long long)H.sync_checks,
           (unsigned long long)H.failures, (double)(clock() - t0) / CLOCKS_PER_SEC);
    memdev_free(&H.cdev);
    reset_oracle();
    free(H.S); free(H.ops); free(H.p); free(H.base); free(H.img);
    return H.failures ? 1 : 0;
}
