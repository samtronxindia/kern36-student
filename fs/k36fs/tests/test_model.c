/* Model-based test: long random operation sequences run against K36FS and an in-memory
 * reference model; results of every call must match, and the whole tree (names, types, link
 * counts, inode identity, sizes, contents, symlink targets) is compared periodically and
 * after every remount. fsck runs at every remount. */
#include "memdev.h"
#include "model.h"
#include "kfs_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void rep(void *c, const char *m) { (void)c; printf("    fsck: %s\n", m); }

static int run(uint64_t seed, int nops, uint64_t blocks, uint32_t agb, unsigned long *stats) {
    struct memdev m;
    memdev_init(&m, blocks);
    struct kfs_format_opts fo = { .label = "model", .now_ns = seed };
    struct kfs_format_ext fx = { .ag_blocks = agb };
    struct kfs_fs *fs;
    if (kfs_format_ex(&m.bd, &fo, &fx) < 0 || kfs_mount(&m.bd, 0, &fs) < 0) { printf("format/mount failed\n"); return -1; }
    struct mstate s;
    mstate_init(&s, KFS_ROOT_INO);
    uint64_t rng = seed;
    char why[512], ob[200];
    int fail = 0;
    for (int i = 0; i < nops && !fail; i++) {
        struct mop op;
        model_gen(&s, &rng, &op, 1);
        if (op.kind == OP_REMOUNT) {
            if (kfs_unmount(fs) < 0) { printf("seed %llu op %d: unmount failed\n", (unsigned long long)seed, i); fail = 1; break; }
            int p = kfs_fsck(&m.bd, 0, rep, 0);
            if (p != 0) { printf("seed %llu op %d: fsck found %d problems\n", (unsigned long long)seed, i, p); fail = 1; break; }
            if (kfs_mount(&m.bd, 0, &fs) < 0) { printf("remount failed\n"); fail = 1; break; }
            stats[1]++;
            if (model_compare(fs, &s, 0, 0, why, sizeof why) < 0) {
                printf("seed %llu op %d: after remount: %s\n", (unsigned long long)seed, i, why);
                fail = 1;
            }
            continue;
        }
        struct mstate before;
        mstate_copy(&before, &s);
        int want = model_apply(&s, &op);
        kfs_ino_t newino = 0;
        int got = fs_apply(fs, &before, &op, &newino);
        if (op.new_ino && want == 0) s.f[op.new_ino].fsino = newino;
        mstate_free(&before);
        stats[0]++;
        if (got != want) {
            printf("seed %llu op %d %s: fs returned %d (%s), model expects %d\n", (unsigned long long)seed, i,
                   mop_str(&op, ob, sizeof ob), got, kfs_strerror(got), want);
            fail = 1;
            break;
        }
        if (i % 50 == 49 && model_compare(fs, &s, 0, 0, why, sizeof why) < 0) {
            printf("seed %llu op %d (%s): %s\n", (unsigned long long)seed, i, mop_str(&op, ob, sizeof ob), why);
            fail = 1;
        }
        stats[2] += (got != 0);
    }
    if (!fail) {
        if (model_compare(fs, &s, 0, 0, why, sizeof why) < 0) { printf("seed %llu final: %s\n", (unsigned long long)seed, why); fail = 1; }
        if (kfs_unmount(fs) < 0) fail = 1;
        else if (kfs_fsck(&m.bd, 0, rep, 0) != 0) { printf("seed %llu: final fsck failed\n", (unsigned long long)seed); fail = 1; }
    } else {
        kfs_unmount(fs);
    }
    mstate_free(&s);
    memdev_free(&m);
    return fail ? -1 : 0;
}

int main(int argc, char **argv) {
    int full = !(argc > 1 && !strcmp(argv[1], "quick"));
    kfs_log_quiet = 1;
    int seeds = full ? 16 : 4, nops = full ? 5000 : 1500;
    unsigned long stats[3] = {0, 0, 0};
    int failed = 0;
    for (int k = 0; k < seeds; k++) {
        uint64_t seed = 0x1234567ull + (uint64_t)k * 7919;
        /* alternate geometry: one big AG vs. many small AGs */
        if (run(seed, nops, 16384, k % 2 ? 1024 : 0, stats) < 0) failed++;
    }
    printf("model test: %d seeds x %d ops: %lu operations (%lu expected errors matched), %lu remounts, %d failing seeds\n",
           seeds, nops, stats[0], stats[2], stats[1], failed);
    return failed ? 1 : 0;
}
