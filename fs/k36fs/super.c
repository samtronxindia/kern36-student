/* K36FS - format, mount, unmount, sync, statfs.
 *
 * Mount order matters:
 *   1. read and verify the superblock (fall back to the backup copy in the last block);
 *   2. replay the journal (to disk, or into memory for a read-only mount);
 *   3. load the AG headers (allocator state) - only now are they up to date;
 *   4. read-write mounts finish interrupted truncates/deletes from the orphan list and mark
 *      the superblock MOUNTED.
 * Unmount commits, checkpoints (so the journal is empty), marks the superblock CLEAN with
 * exact free counts, and refreshes the backup superblock.
 */
#include "kfs_internal.h"

#define KFS_MOUNT_FORMAT 0x80000000u   /* internal: kfs_format creating the root */

/* ------------------------------------------------------------------ device wrappers */

int kfs_dev_read(struct kfs_fs *fs, uint64_t blk, uint32_t n, void *buf) {
    if (blk >= fs->dev->block_count || n > fs->dev->block_count - blk) return KFS_ECORRUPT;
    return fs->dev->read(fs->dev->ctx, blk, n, buf) < 0 ? KFS_EIO : 0;
}

int kfs_dev_write(struct kfs_fs *fs, uint64_t blk, uint32_t n, const void *buf) {
    if (blk >= fs->dev->block_count || n > fs->dev->block_count - blk) return KFS_ECORRUPT;
    KFS_ASSERT(!fs->rdonly);
    return fs->dev->write(fs->dev->ctx, blk, n, buf) < 0 ? KFS_EIO : 0;
}

int kfs_dev_flush(struct kfs_fs *fs) {
    if (!fs->dev->flush) return 0;
    return fs->dev->flush(fs->dev->ctx) < 0 ? KFS_EIO : 0;
}

/* ------------------------------------------------------------------ superblock checks */

static uint32_t seed_of(const uint8_t uuid[16]) { return kfs_crc32c(~0u, uuid, 16); }

/* Verify a superblock image found at `where`. */
static int sb_check(const uint8_t *blk, uint64_t where, uint64_t dev_blocks) {
    const struct kfs_dsuper *s = (const struct kfs_dsuper *)blk;
    if (s->h.magic != KFS_MAGIC_SUPER || s->h.blocknr != where) return KFS_EBADFS;
    if (s->h.csum != kfs_block_csum(seed_of(s->uuid), blk)) return KFS_ECORRUPT;
    if (s->version != KFS_VERSION || s->block_size != KFS_BS) return KFS_EBADFS;
    if (s->feat_incompat & ~KFS_FEAT_INCOMPAT_SUPP) return KFS_EBADFS;
    /* geometry */
    if (s->block_count > dev_blocks || s->block_count < 64 || s->journal_start != 1 ||
        s->journal_blocks < 64 || s->ag_start != 1 + (uint64_t)s->journal_blocks ||
        s->ag_blocks < 32 || s->ag_blocks > KFS_BITMAP_BITS || s->ag_count == 0 ||
        s->inodes_per_ag == 0 || s->inodes_per_ag % KFS_INODES_PER_BLOCK ||
        s->inodes_per_ag > KFS_BITMAP_BITS || s->itable_blocks != s->inodes_per_ag / KFS_INODES_PER_BLOCK ||
        s->last_ag_blocks == 0 || s->last_ag_blocks > s->ag_blocks ||
        s->last_ag_blocks < KFS_AG_META_BLOCKS + s->itable_blocks + 1 ||
        s->inode_count != (uint64_t)s->ag_count * s->inodes_per_ag ||
        s->ag_start + (uint64_t)(s->ag_count - 1) * s->ag_blocks + s->last_ag_blocks > s->block_count - 1 ||
        s->backup_sb_block != s->block_count - 1 || s->root_ino != KFS_ROOT_INO)
        return KFS_ECORRUPT;
    return 0;
}

int kfs_probe(struct kfs_blockdev *dev) {
    if (!dev || dev->block_count < 64) return KFS_EBADFS;
    uint8_t *b = kfs_malloc(KFS_BS);
    if (!b) return KFS_ENOMEM;
    int r = dev->read(dev->ctx, 0, 1, b) < 0 ? KFS_EIO : sb_check(b, 0, dev->block_count);
    if (r < 0 && r != KFS_EIO) {
        uint64_t bk = dev->block_count - 1;
        if (dev->read(dev->ctx, bk, 1, b) == 0 && sb_check(b, bk, dev->block_count) == 0) r = 0;
    }
    kfs_free(b);
    return r < 0 ? (r == KFS_EIO ? r : KFS_EBADFS) : 0;
}

/* kfs_probe, and the volume's label (NUL-terminated; "" when there is none). The kernel uses
 * it to tell the root volume from a data volume before mounting anything. */
int kfs_probe_label(struct kfs_blockdev *dev, char label[33]) {
    label[0] = 0;
    if (!dev || dev->block_count < 64) return KFS_EBADFS;
    uint8_t *b = kfs_malloc(KFS_BS);
    if (!b) return KFS_ENOMEM;
    int r = dev->read(dev->ctx, 0, 1, b) < 0 ? KFS_EIO : sb_check(b, 0, dev->block_count);
    if (r < 0 && r != KFS_EIO) {
        uint64_t bk = dev->block_count - 1;
        if (dev->read(dev->ctx, bk, 1, b) == 0 && sb_check(b, bk, dev->block_count) == 0) r = 0;
    }
    if (r == 0) {
        memcpy(label, ((const struct kfs_dsuper *)b)->label, 32);
        label[32] = 0;
    }
    kfs_free(b);
    return r < 0 ? (r == KFS_EIO ? r : KFS_EBADFS) : 0;
}

/* ------------------------------------------------------------------ fs object */

static void fs_free(struct kfs_fs *fs) {
    if (!fs) return;
    kfs_cache_destroy(fs);
    kfs_pending_clear(fs);
    kfs_free(fs->ag_pending);
    kfs_free(fs->ag_free_blocks);
    kfs_free(fs->ag_free_inodes);
    kfs_free(fs->ag_dirs);
    kfs_free(fs->h_freed);
    kfs_free(fs->bounce);
    kfs_free(fs->holds);
    kfs_journal_destroy(fs);
    kfs_free(fs);
}

static void geom_from_sb(struct kfs_fs *fs, const struct kfs_dsuper *s) {
    memcpy(fs->uuid, s->uuid, 16);
    fs->csum_seed = seed_of(s->uuid);
    fs->hash_seed = s->hash_seed;
    fs->block_count = s->block_count;
    fs->journal_start = s->journal_start;
    fs->journal_blocks = s->journal_blocks;
    fs->ag_start = s->ag_start;
    fs->ag_count = s->ag_count;
    fs->ag_blocks = s->ag_blocks;
    fs->last_ag_blocks = s->last_ag_blocks;
    fs->ipg = s->inodes_per_ag;
    fs->itable_blocks = s->itable_blocks;
    fs->inode_count = s->inode_count;
    fs->backup_sb = s->backup_sb_block;
    fs->version = s->version;
}

static int fs_alloc_state(struct kfs_fs *fs, uint32_t cache_blocks) {
    fs->ag_free_blocks = kfs_zalloc(sizeof(uint32_t) * fs->ag_count);
    fs->ag_free_inodes = kfs_zalloc(sizeof(uint32_t) * fs->ag_count);
    fs->ag_dirs = kfs_zalloc(sizeof(uint32_t) * fs->ag_count);
    fs->ag_pending = kfs_zalloc(sizeof(uint64_t *) * fs->ag_count);
    fs->bounce = kfs_malloc(KFS_BS);
    fs->j.scratch = kfs_malloc(KFS_BS);
    if (!fs->ag_free_blocks || !fs->ag_free_inodes || !fs->ag_dirs || !fs->ag_pending ||
        !fs->bounce || !fs->j.scratch)
        return KFS_ENOMEM;
    kfs_list_init(&fs->j.txn_bufs);
    kfs_list_init(&fs->j.ckpt_bufs);
    kfs_list_init(&fs->j.h_undo);
    if (cache_blocks < 256) cache_blocks = 256;
    return kfs_cache_init(fs, cache_blocks);
}

/* ------------------------------------------------------------------ format */

static uint64_t mix64(uint64_t x) {
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

int kfs_format(struct kfs_blockdev *dev, const struct kfs_format_opts *opts) {
    return kfs_format_ex(dev, opts, 0);
}

int kfs_format_ex(struct kfs_blockdev *dev, const struct kfs_format_opts *opts,
                  const struct kfs_format_ext *ext) {
    static const struct kfs_format_opts defaults;
    if (!dev) return KFS_EINVAL;
    if (!opts) opts = &defaults;
    uint64_t n = dev->block_count;
    if (n < 1024) return KFS_EINVAL;             /* 4 MiB minimum */
    if (n > (1ull << 48)) return KFS_EFBIG;
    uint64_t j = opts->journal_blocks;
    if (!j) {
        j = n / 32;
        if (j < 256) j = 256;
        if (j > 16384) j = 16384;
    }
    if (j < 256 || j > 65536 || j > n / 2) return KFS_EINVAL;
    uint32_t agb = ext && ext->ag_blocks ? ext->ag_blocks : KFS_BITMAP_BITS;
    if (agb < 64 || agb > KFS_BITMAP_BITS) return KFS_EINVAL;
    uint64_t ag_start = 1 + j;
    uint64_t usable = n - 1 - ag_start;
    uint64_t agc = (usable + agb - 1) / agb;
    uint64_t base = usable < agb ? usable : agb;
    uint64_t ipg;
    if (opts->inode_count) ipg = (opts->inode_count + agc - 1) / agc;
    else ipg = base / 4;                         /* one inode per 16 KiB */
    ipg = (ipg + 15) & ~15ull;
    if (ipg < 16) ipg = 16;
    if (ipg > KFS_BITMAP_BITS) ipg = KFS_BITMAP_BITS;
    uint32_t itb = (uint32_t)(ipg / KFS_INODES_PER_BLOCK);
    uint32_t min_ag = KFS_AG_META_BLOCKS + itb + 16;
    if (agb < min_ag) return KFS_EINVAL;
    uint64_t last = usable - (agc - 1) * agb;
    if (last < min_ag) {
        if (agc == 1) return KFS_EINVAL;
        agc--;
        last = agb;                              /* the leftover tail stays unused */
    }
    if (agc > 0xFFFFFFFFull) return KFS_EFBIG;

    struct kfs_fs *fs = kfs_zalloc(sizeof(*fs));
    if (!fs) return KFS_ENOMEM;
    uint8_t *blk = kfs_malloc(KFS_BS), *zero = kfs_zalloc(16 * KFS_BS);
    int r = 0;
    if (!blk || !zero) { r = KFS_ENOMEM; goto out; }

    struct kfs_dsuper *s = (struct kfs_dsuper *)blk;
    memset(blk, 0, KFS_BS);
    s->h.magic = KFS_MAGIC_SUPER;
    s->version = KFS_VERSION;
    s->block_size = KFS_BS;
    s->block_count = n;
    s->feat_compat = KFS_FEAT_COMPAT_BACKUP_SB;
    s->feat_incompat = KFS_FEAT_INCOMPAT_SUPP;
    s->state = KFS_SB_STATE_CLEAN;
    if (opts->uuid) {
        memcpy(s->uuid, opts->uuid, 16);
    } else {
        uint64_t a = mix64(opts->now_ns ^ n), b = mix64(a ^ (uint64_t)(uintptr_t)dev->ctx);
        memcpy(s->uuid, &a, 8);
        memcpy(s->uuid + 8, &b, 8);
        s->uuid[6] = (uint8_t)((s->uuid[6] & 0x0F) | 0x40);   /* RFC 4122 version 4 style */
        s->uuid[8] = (uint8_t)((s->uuid[8] & 0x3F) | 0x80);
    }
    if (opts->label) {
        size_t l = strnlen(opts->label, 31);
        memcpy(s->label, opts->label, l);
    }
    s->journal_start = 1;
    s->journal_blocks = (uint32_t)j;
    s->ag_count = (uint32_t)agc;
    s->ag_start = ag_start;
    s->ag_blocks = agb;
    s->inodes_per_ag = (uint32_t)ipg;
    s->last_ag_blocks = (uint32_t)last;
    s->itable_blocks = itb;
    s->inode_count = agc * ipg;
    uint64_t hs;
    memcpy(&hs, s->uuid + 4, 8);
    s->hash_seed = mix64(hs);
    s->mkfs_time_ns = s->write_time_ns = opts->now_ns;
    s->backup_sb_block = n - 1;
    s->root_ino = KFS_ROOT_INO;

    fs->dev = dev;
    geom_from_sb(fs, s);
    if ((r = fs_alloc_state(fs, 256)) < 0) goto out;

    uint64_t free_b = 0, free_i = 0;
    /* allocation groups */
    for (uint32_t ag = 0; ag < agc; ag++) {
        uint64_t b0 = kfs_ag_base(fs, ag);
        uint32_t size = kfs_ag_size(fs, ag);
        uint32_t meta = KFS_AG_META_BLOCKS + itb;
        uint8_t *g = fs->j.scratch;
        /* block bitmap: metadata blocks and the bits past the AG's end are "used" */
        memset(g, 0, KFS_BS);
        struct kfs_bhdr *h = (struct kfs_bhdr *)g;
        h->magic = KFS_MAGIC_BBITMAP; h->blocknr = b0 + 1; h->owner = ag;
        for (uint32_t i = 0; i < KFS_BITMAP_BITS; i++)
            if (i < meta || i >= size) kfs_bit_set(g + 32, i);
        h->csum = kfs_block_csum(fs->csum_seed, g);
        if ((r = kfs_dev_write(fs, b0 + 1, 1, g)) < 0) goto out;
        /* inode bitmap: inode 0 is reserved, inode 1 is the root directory */
        memset(g, 0, KFS_BS);
        h->magic = KFS_MAGIC_IBITMAP; h->blocknr = b0 + 2; h->owner = ag;
        for (uint32_t i = (uint32_t)ipg; i < KFS_BITMAP_BITS; i++) kfs_bit_set(g + 32, i);
        uint32_t used_i = 0;
        if (ag == 0) { kfs_bit_set(g + 32, 0); kfs_bit_set(g + 32, 1); used_i = 2; }
        h->csum = kfs_block_csum(fs->csum_seed, g);
        if ((r = kfs_dev_write(fs, b0 + 2, 1, g)) < 0) goto out;
        /* inode table */
        for (uint32_t k = 0; k < itb; k += 16) {
            uint32_t c = itb - k < 16 ? itb - k : 16;
            if ((r = kfs_dev_write(fs, b0 + 3 + k, c, zero)) < 0) goto out;
        }
        /* header */
        memset(g, 0, KFS_BS);
        struct kfs_dag *d = (struct kfs_dag *)g;
        d->h.magic = KFS_MAGIC_AGHDR; d->h.blocknr = b0; d->h.owner = ag;
        d->ag_index = ag;
        d->ag_blocks = size;
        d->free_blocks = size - meta;
        d->free_inodes = (uint32_t)ipg - used_i;
        d->used_dirs = ag == 0 ? 1 : 0;
        d->itable_blocks = itb;
        d->block_bitmap = b0 + 1;
        d->inode_bitmap = b0 + 2;
        d->inode_table = b0 + 3;
        d->first_data = b0 + meta;
        d->h.csum = kfs_block_csum(fs->csum_seed, g);
        if ((r = kfs_dev_write(fs, b0, 1, g)) < 0) goto out;
        free_b += d->free_blocks;
        free_i += d->free_inodes;
    }
    /* journal */
    if ((r = kfs_journal_reset(fs, dev, 1, (uint32_t)j, fs->csum_seed, 1)) < 0) goto out;
    /* superblock + backup */
    s->free_blocks = free_b;
    s->free_inodes = free_i;
    s->h.blocknr = 0;
    s->h.csum = kfs_block_csum(fs->csum_seed, blk);
    if ((r = kfs_dev_write(fs, 0, 1, blk)) < 0) goto out;
    s->h.blocknr = n - 1;
    s->h.csum = kfs_block_csum(fs->csum_seed, blk);
    if ((r = kfs_dev_write(fs, n - 1, 1, blk)) < 0) goto out;
    if ((r = kfs_dev_flush(fs)) < 0) goto out;
    fs_free(fs);
    fs = 0;

    /* The root directory is created through the normal journalled path. */
    struct kfs_fs *m;
    if ((r = kfs_mount(dev, KFS_MOUNT_FORMAT, &m)) < 0) goto out;
    kfs_set_clock(m, 0);
    if ((r = kfs_tx_begin(m, KFS_CREDITS_NS)) == 0) {
        struct kfs_iref root;
        int e = kfs_inode_init(m, KFS_ROOT_INO, KFS_S_IFDIR | 0755, &root);
        if (e == 0) {
            root.di->nlink = 2;
            root.di->parent = KFS_ROOT_INO;
            root.di->atime_ns = root.di->mtime_ns = root.di->ctime_ns = root.di->crtime_ns = opts->now_ns;
            e = kfs_dir_init(m, &root);
            kfs_iput(m, &root);
        }
        r = kfs_tx_end(m, e);
    }
    int r2 = kfs_unmount(m);
    if (r == 0) r = r2;
out:
    kfs_free(blk);
    kfs_free(zero);
    fs_free(fs);
    return r;
}

/* ------------------------------------------------------------------ mount */

int kfs_mount(struct kfs_blockdev *dev, unsigned flags, struct kfs_fs **out) {
    return kfs_mount_ex(dev, flags, 0, out);
}

static int mark_state(struct kfs_fs *fs, uint32_t state, int count_mount) {
    int e = kfs_tx_begin(fs, 4);
    if (e < 0) return e;
    struct kfs_buf *sb;
    if ((e = kfs_sb_get(fs, &sb)) == 0) {
        if ((e = kfs_tx_dirty(fs, sb)) == 0) {
            struct kfs_dsuper *s = (struct kfs_dsuper *)sb->data;
            uint64_t fb, fi;
            kfs_count_free(fs, &fb, &fi);
            s->state = state;
            s->free_blocks = fb;
            s->free_inodes = fi;
            s->write_time_ns = kfs_now(fs);
            if (count_mount) { s->mount_count++; s->mount_time_ns = s->write_time_ns; }
        }
        kfs_brelse(fs, sb);
    }
    if ((e = kfs_tx_end(fs, e)) < 0) return e;
    return kfs_commit(fs);
}

int kfs_mount_ex(struct kfs_blockdev *dev, unsigned flags, const struct kfs_mount_opts *mo,
                 struct kfs_fs **out) {
    *out = 0;
    if (!dev || dev->block_count < 64) return KFS_EBADFS;
    struct kfs_fs *fs = kfs_zalloc(sizeof(*fs));
    uint8_t *blk = kfs_malloc(KFS_BS);
    int r;
    if (!fs || !blk) { kfs_free(fs); kfs_free(blk); return KFS_ENOMEM; }
    fs->dev = dev;
    fs->mflags = flags;
    fs->rdonly = (flags & KFS_MOUNT_RDONLY) != 0;
    int used_backup = 0;
    if (dev->read(dev->ctx, 0, 1, blk) < 0) { r = KFS_EIO; goto fail; }
    r = sb_check(blk, 0, dev->block_count);
    if (r < 0) {
        uint64_t bk = dev->block_count - 1;
        int r2 = dev->read(dev->ctx, bk, 1, blk) < 0 ? KFS_EIO : sb_check(blk, bk, dev->block_count);
        if (r2 < 0) goto fail;
        kfs_log("k36fs: primary superblock bad (%d), using the backup\n", r);
        used_backup = 1;
        r = 0;
    }
    struct kfs_dsuper *s = (struct kfs_dsuper *)blk;
    if ((s->feat_ro_compat & ~KFS_FEAT_RO_COMPAT_SUPP) && !fs->rdonly) { r = KFS_EROFS; goto fail; }
    geom_from_sb(fs, s);
    fs->dirty_mounted = s->state != KFS_SB_STATE_CLEAN;
    if ((r = fs_alloc_state(fs, mo && mo->cache_blocks ? mo->cache_blocks : 4096)) < 0) goto fail;
    fs->j.commit_every = mo && mo->commit_every ? mo->commit_every : 32;
    fs->j.jsb_blk = fs->journal_start;
    if (used_backup) {
        /* Rebuild the primary from the backup before anything reads block 0. */
        s->h.blocknr = 0;
        s->h.csum = kfs_block_csum(fs->csum_seed, blk);
        if (fs->rdonly) {
            if (!kfs_cache_insert_replay(fs, 0, blk)) { r = KFS_ENOMEM; goto fail; }
        } else if ((r = kfs_dev_write(fs, 0, 1, blk)) < 0 || (r = kfs_dev_flush(fs)) < 0) {
            goto fail;
        }
    }
    if ((r = kfs_journal_load(fs)) < 0) goto fail;
    fs->j.max_txn = fs->j.log_len / 2;
    if (fs->j.max_txn > fs->cache.max_bufs / 4) fs->j.max_txn = fs->cache.max_bufs / 4;
    if ((r = kfs_ag_load(fs)) < 0) goto fail;
    struct kfs_iref root;
    if ((r = kfs_iget(fs, KFS_ROOT_INO, &root)) < 0) {
        /* Only kfs_format itself may mount a volume whose root does not exist yet. */
        if (!(r == KFS_ENOENT && (flags & KFS_MOUNT_FORMAT))) {
            if (r == KFS_ENOENT) r = KFS_ECORRUPT;
            goto fail;
        }
    } else {
        int ok = (root.di->mode & KFS_S_IFMT) == KFS_S_IFDIR;
        kfs_iput(fs, &root);
        if (!ok) { r = KFS_ECORRUPT; goto fail; }
    }
    if (!fs->rdonly) {
        if ((r = kfs_process_orphans(fs)) < 0) goto fail;
        if ((r = mark_state(fs, KFS_SB_STATE_MOUNTED, 1)) < 0) goto fail;
    }
    kfs_free(blk);
    KFS_TRACE_F(fs, KFS_TF_MOUNT, fs->j.replayed_txns, fs->rdonly);
    *out = fs;
    return 0;
fail:
    kfs_free(blk);
    if (fs->j.in_handle) kfs_tx_end(fs, r);
    fs_free(fs);
    return r;
}

int kfs_sync(struct kfs_fs *fs) {
    if (fs->rdonly) return 0;
    int r = kfs_commit(fs);
    if (r < 0) return r;
    /* Even with no metadata change, in-place data overwrites must reach the media. */
    return kfs_dev_flush(fs) < 0 ? KFS_EIO : 0;
}

int kfs_unmount(struct kfs_fs *fs) {
    if (!fs) return KFS_EINVAL;
    KFS_TRACE_F(fs, KFS_TF_UNMOUNT, 0, 0);
    int rh = kfs_release_all_holds(fs), r = 0;
    if (!fs->rdonly && !fs->error) {
        r = mark_state(fs, KFS_SB_STATE_CLEAN, 0);
        if (r == 0) r = kfs_checkpoint(fs);
        if (r == 0) {
            /* refresh the backup superblock from the (now checkpointed) primary */
            struct kfs_buf *sb;
            if ((r = kfs_sb_get(fs, &sb)) == 0) {
                memcpy(fs->bounce, sb->data, KFS_BS);
                kfs_brelse(fs, sb);
                struct kfs_dsuper *s = (struct kfs_dsuper *)fs->bounce;
                s->h.blocknr = fs->backup_sb;
                s->h.csum = kfs_block_csum(fs->csum_seed, fs->bounce);
                if ((r = kfs_dev_write(fs, fs->backup_sb, 1, fs->bounce)) == 0) r = kfs_dev_flush(fs);
            }
        }
    } else if (fs->error) {
        r = fs->error;
    }
    fs_free(fs);
    return r ? r : rh;
}

int kfs_statfs(struct kfs_fs *fs, struct kfs_statfs *out) {
    memset(out, 0, sizeof(*out));
    out->total_blocks = fs->block_count;
    out->total_inodes = fs->inode_count;
    kfs_count_free(fs, &out->free_blocks, &out->free_inodes);
    out->journal_blocks = fs->journal_blocks;
    out->journal_replayed_txns = fs->j.replayed_txns;
    out->version = fs->version;
    memcpy(out->uuid, fs->uuid, 16);
    struct kfs_buf *sb;
    int r = kfs_sb_get(fs, &sb);
    if (r < 0) return r;
    memcpy(out->label, ((struct kfs_dsuper *)sb->data)->label, 31);
    out->label[31] = 0;
    kfs_brelse(fs, sb);
    return 0;
}
