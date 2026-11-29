/* K36FS - allocation groups: block and inode allocation.
 *
 * The volume after the journal is cut into allocation groups (AGs) of up to 32512 blocks
 * (127 MiB), the number of bits that fits in one checksummed bitmap block. Each AG is
 * self-contained: header (free counts), block bitmap, inode bitmap, inode table, data. This
 * keeps every bitmap update to one block, lets the allocator skip full AGs from the counts
 * in memory, and gives locality: a file's inode and blocks live in the same AG as its
 * directory when possible, and new directories are spread across AGs (an idea from FFS
 * cylinder groups and ext4's Orlov allocator, much simplified).
 *
 * Reuse rule: a block freed by the running transaction is recorded in a per-AG "pending"
 * bitmap and is not handed out again until that transaction commits. Otherwise a crash
 * before the commit would resurrect the old owner pointing at the new owner's data.
 */
#include "kfs_internal.h"

uint64_t kfs_ag_base(struct kfs_fs *fs, uint32_t ag) {
    return fs->ag_start + (uint64_t)ag * fs->ag_blocks;
}
uint32_t kfs_ag_size(struct kfs_fs *fs, uint32_t ag) {
    return ag + 1 == fs->ag_count ? fs->last_ag_blocks : fs->ag_blocks;
}
uint64_t kfs_ag_first_data(struct kfs_fs *fs, uint32_t ag) {
    return kfs_ag_base(fs, ag) + KFS_AG_META_BLOCKS + fs->itable_blocks;
}

int kfs_ag_of(struct kfs_fs *fs, uint64_t blk, uint32_t *ag) {
    if (blk < fs->ag_start) return KFS_ECORRUPT;
    uint64_t a = (blk - fs->ag_start) / fs->ag_blocks;
    if (a >= fs->ag_count) return KFS_ECORRUPT;
    if (blk - kfs_ag_base(fs, (uint32_t)a) >= kfs_ag_size(fs, (uint32_t)a)) return KFS_ECORRUPT;
    *ag = (uint32_t)a;
    return 0;
}

static int ag_hdr(struct kfs_fs *fs, uint32_t ag, struct kfs_buf **out) {
    int r = kfs_bread(fs, kfs_ag_base(fs, ag), KFS_BT_AGHDR, ag, out);
    if (r < 0) return r;
    const struct kfs_dag *d = (const struct kfs_dag *)(*out)->data;
    if (d->ag_index != ag || d->ag_blocks != kfs_ag_size(fs, ag) ||
        d->free_blocks > d->ag_blocks || d->free_inodes > fs->ipg ||
        d->block_bitmap != kfs_ag_base(fs, ag) + 1 || d->inode_bitmap != kfs_ag_base(fs, ag) + 2 ||
        d->inode_table != kfs_ag_base(fs, ag) + 3) {
        kfs_brelse(fs, *out);
        *out = 0;
        kfs_log("k36fs: AG %u header inconsistent\n", (unsigned)ag);
        return KFS_ECORRUPT;
    }
    return 0;
}

int kfs_ag_load(struct kfs_fs *fs) {
    for (uint32_t ag = 0; ag < fs->ag_count; ag++) {
        struct kfs_buf *b;
        int r = ag_hdr(fs, ag, &b);
        if (r < 0) return r;
        const struct kfs_dag *d = (const struct kfs_dag *)b->data;
        fs->ag_free_blocks[ag] = d->free_blocks;
        fs->ag_free_inodes[ag] = d->free_inodes;
        fs->ag_dirs[ag] = d->used_dirs;
        kfs_brelse(fs, b);
    }
    return 0;
}

int kfs_count_free(struct kfs_fs *fs, uint64_t *fb, uint64_t *fi) {
    uint64_t b = 0, i = 0;
    for (uint32_t ag = 0; ag < fs->ag_count; ag++) { b += fs->ag_free_blocks[ag]; i += fs->ag_free_inodes[ag]; }
    *fb = b; *fi = i;
    return 0;
}

/* ---------------- pending frees ---------------- */

static int pending_mark(struct kfs_fs *fs, uint32_t ag, uint32_t bit, uint32_t len) {
    if (!fs->ag_pending[ag]) {
        fs->ag_pending[ag] = kfs_zalloc(KFS_BITMAP_BYTES);
        if (!fs->ag_pending[ag]) return KFS_ENOMEM;
    }
    uint8_t *pm = (uint8_t *)fs->ag_pending[ag];
    for (uint32_t i = 0; i < len; i++) kfs_bit_set(pm, bit + i);
    if (fs->h_nfreed == fs->h_cap_freed) {
        uint32_t nc = fs->h_cap_freed ? fs->h_cap_freed * 2 : 32;
        struct kfs_pending *n = kfs_malloc(sizeof(*n) * nc);
        if (!n) return KFS_ENOMEM;
        if (fs->h_nfreed) memcpy(n, fs->h_freed, sizeof(*n) * fs->h_nfreed);
        kfs_free(fs->h_freed);
        fs->h_freed = n;
        fs->h_cap_freed = nc;
    }
    fs->h_freed[fs->h_nfreed].start = kfs_ag_base(fs, ag) + bit;
    fs->h_freed[fs->h_nfreed].len = len;
    fs->h_nfreed++;
    return 0;
}

void kfs_pending_clear(struct kfs_fs *fs) {
    if (!fs->ag_pending) return;
    for (uint32_t ag = 0; ag < fs->ag_count; ag++) {
        kfs_free(fs->ag_pending[ag]);
        fs->ag_pending[ag] = 0;
    }
}

void kfs_pending_abort(struct kfs_fs *fs) {
    for (uint32_t k = 0; k < fs->h_nfreed; k++) {
        uint32_t ag;
        if (kfs_ag_of(fs, fs->h_freed[k].start, &ag) < 0 || !fs->ag_pending[ag]) continue;
        uint32_t bit = (uint32_t)(fs->h_freed[k].start - kfs_ag_base(fs, ag));
        for (uint32_t i = 0; i < fs->h_freed[k].len; i++)
            kfs_bit_clr((uint8_t *)fs->ag_pending[ag], bit + i);
    }
    fs->h_nfreed = 0;
}

void kfs_pending_handle_done(struct kfs_fs *fs) { fs->h_nfreed = 0; }

/* ---------------- bitmap search ---------------- */

/* First bit >= from and < end that is clear in bm and in pend (pend may be NULL). */
static int64_t find_free(const uint64_t *bm, const uint64_t *pend, uint32_t from, uint32_t end) {
    while (from < end) {
        uint32_t w = from >> 6;
        uint64_t used = bm[w] | (pend ? pend[w] : 0);
        used |= (1ull << (from & 63)) - 1;          /* ignore bits below from */
        if (~used) {
            uint32_t bit = (w << 6) + (uint32_t)__builtin_ctzll(~used);
            return bit < end ? (int64_t)bit : -1;
        }
        from = (w + 1) << 6;
    }
    return -1;
}

static int bit_free(const uint64_t *bm, const uint64_t *pend, uint32_t i) {
    uint64_t m = 1ull << (i & 63);
    return !(bm[i >> 6] & m) && !(pend && (pend[i >> 6] & m));
}

/* Allocate up to `want` contiguous blocks, preferably starting at `goal`. */
int kfs_balloc(struct kfs_fs *fs, uint64_t goal, uint32_t want, uint64_t *start, uint32_t *got) {
    uint32_t gag = 0;
    if (want == 0) want = 1;
    if (goal == 0 || kfs_ag_of(fs, goal, &gag) < 0) { gag = 0; goal = 0; }
    for (uint32_t k = 0; k < fs->ag_count; k++) {
        uint32_t ag = (gag + k) % fs->ag_count;
        if (fs->ag_free_blocks[ag] == 0) continue;
        uint32_t size = kfs_ag_size(fs, ag);
        uint32_t lo = KFS_AG_META_BLOCKS + fs->itable_blocks;
        uint32_t from = lo;
        if (k == 0 && goal) {
            uint32_t g = (uint32_t)(goal - kfs_ag_base(fs, ag));
            if (g > lo && g < size) from = g;
        }
        struct kfs_buf *bb;
        int r = kfs_bread(fs, kfs_ag_base(fs, ag) + 1, KFS_BT_BBITMAP, ag, &bb);
        if (r < 0) return r;
        const uint64_t *bm = (const uint64_t *)(bb->data + 32);
        const uint64_t *pend = fs->ag_pending[ag];
        /* Prefer the goal itself or the first free run after it; wrap around once. */
        int64_t f = find_free(bm, pend, from, size);
        if (f < 0 && from > lo) f = find_free(bm, pend, lo, from);
        if (f < 0) { kfs_brelse(fs, bb); continue; }
        uint32_t s = (uint32_t)f, n = 1;
        while (n < want && s + n < size && bit_free(bm, pend, s + n)) n++;
        struct kfs_buf *hb;
        if ((r = ag_hdr(fs, ag, &hb)) < 0) { kfs_brelse(fs, bb); return r; }
        struct kfs_dag *d = (struct kfs_dag *)hb->data;
        if (d->free_blocks < n) {
            kfs_log("k36fs: AG %u free count below bitmap\n", (unsigned)ag);
            kfs_brelse(fs, hb); kfs_brelse(fs, bb);
            return KFS_ECORRUPT;
        }
        if ((r = kfs_tx_dirty(fs, bb)) < 0 || (r = kfs_tx_dirty(fs, hb)) < 0) {
            kfs_brelse(fs, hb); kfs_brelse(fs, bb);
            return r;
        }
        for (uint32_t i = 0; i < n; i++) kfs_bit_set(bb->data + 32, s + i);
        d->free_blocks -= n;
        fs->ag_free_blocks[ag] = d->free_blocks;
        kfs_brelse(fs, hb);
        kfs_brelse(fs, bb);
        *start = kfs_ag_base(fs, ag) + s;
        *got = n;
        return 0;
    }
    return KFS_ENOSPC;
}

int kfs_bfree(struct kfs_fs *fs, uint64_t start, uint64_t len, int meta) {
    while (len) {
        uint32_t ag;
        int r = kfs_ag_of(fs, start, &ag);
        if (r < 0) return r;
        uint32_t bit = (uint32_t)(start - kfs_ag_base(fs, ag));
        uint32_t size = kfs_ag_size(fs, ag);
        if (bit < KFS_AG_META_BLOCKS + fs->itable_blocks) return KFS_ECORRUPT;
        uint32_t n = (uint32_t)(len < (uint64_t)(size - bit) ? len : size - bit);
        struct kfs_buf *bb, *hb;
        if ((r = kfs_bread(fs, kfs_ag_base(fs, ag) + 1, KFS_BT_BBITMAP, ag, &bb)) < 0) return r;
        if ((r = ag_hdr(fs, ag, &hb)) < 0) { kfs_brelse(fs, bb); return r; }
        for (uint32_t i = 0; i < n; i++) {
            if (!kfs_bit_test(bb->data + 32, bit + i)) {
                kfs_log("k36fs: freeing free block %llu\n", (unsigned long long)(start + i));
                kfs_brelse(fs, hb); kfs_brelse(fs, bb);
                return KFS_ECORRUPT;
            }
        }
        struct kfs_dag *d = (struct kfs_dag *)hb->data;
        if ((r = kfs_tx_dirty(fs, bb)) < 0 || (r = kfs_tx_dirty(fs, hb)) < 0 ||
            (r = pending_mark(fs, ag, bit, n)) < 0) {
            kfs_brelse(fs, hb); kfs_brelse(fs, bb);
            return r;
        }
        for (uint32_t i = 0; i < n; i++) kfs_bit_clr(bb->data + 32, bit + i);
        d->free_blocks += n;
        fs->ag_free_blocks[ag] = d->free_blocks;
        kfs_brelse(fs, hb);
        kfs_brelse(fs, bb);
        if (meta) {
            /* A journalled copy of a freed metadata block must never be replayed over the
             * block's next user: revoke it, and drop any cached/pending write of it. */
            for (uint32_t i = 0; i < n; i++) {
                if ((r = kfs_tx_revoke(fs, start + i)) < 0) return r;
                if ((r = kfs_bforget(fs, start + i)) < 0) return r;
            }
        }
        start += n;
        len -= n;
    }
    return 0;
}

/* ---------------- inodes ---------------- */

static uint32_t pick_dir_ag(struct kfs_fs *fs, uint32_t parent_ag) {
    /* Spread directories: first AG at or after the rotor with at least average free inodes
     * and blocks; fall back to the parent's AG, then anything with a free inode. */
    uint64_t fb, fi;
    kfs_count_free(fs, &fb, &fi);
    uint64_t avg_b = fb / fs->ag_count, avg_i = fi / fs->ag_count;
    for (uint32_t k = 0; k < fs->ag_count; k++) {
        uint32_t ag = (fs->dir_rotor + k) % fs->ag_count;
        if (fs->ag_free_inodes[ag] && fs->ag_free_inodes[ag] >= avg_i && fs->ag_free_blocks[ag] >= avg_b) {
            fs->dir_rotor = ag + 1;
            return ag;
        }
    }
    return parent_ag;
}

int kfs_ialloc(struct kfs_fs *fs, kfs_ino_t parent, int is_dir, kfs_ino_t *out) {
    uint32_t pag = (uint32_t)(parent / fs->ipg);
    if (pag >= fs->ag_count) pag = 0;
    uint32_t first = is_dir && fs->ag_count > 1 ? pick_dir_ag(fs, pag) : pag;
    for (uint32_t k = 0; k < fs->ag_count; k++) {
        uint32_t ag = (first + k) % fs->ag_count;
        if (fs->ag_free_inodes[ag] == 0) continue;
        struct kfs_buf *ib, *hb;
        int r = kfs_bread(fs, kfs_ag_base(fs, ag) + 2, KFS_BT_IBITMAP, ag, &ib);
        if (r < 0) return r;
        int64_t f = find_free((const uint64_t *)(ib->data + 32), 0, 0, fs->ipg);
        if (f < 0) { kfs_brelse(fs, ib); continue; }
        if ((r = ag_hdr(fs, ag, &hb)) < 0) { kfs_brelse(fs, ib); return r; }
        struct kfs_dag *d = (struct kfs_dag *)hb->data;
        if (d->free_inodes == 0) {
            kfs_brelse(fs, hb); kfs_brelse(fs, ib);
            return KFS_ECORRUPT;
        }
        if ((r = kfs_tx_dirty(fs, ib)) < 0 || (r = kfs_tx_dirty(fs, hb)) < 0) {
            kfs_brelse(fs, hb); kfs_brelse(fs, ib);
            return r;
        }
        kfs_bit_set(ib->data + 32, (uint32_t)f);
        d->free_inodes--;
        if (is_dir) d->used_dirs++;
        fs->ag_free_inodes[ag] = d->free_inodes;
        fs->ag_dirs[ag] = d->used_dirs;
        kfs_brelse(fs, hb);
        kfs_brelse(fs, ib);
        *out = (uint64_t)ag * fs->ipg + (uint64_t)f;
        return 0;
    }
    return KFS_ENOSPC;
}

int kfs_ifree(struct kfs_fs *fs, kfs_ino_t ino, int was_dir) {
    if (ino == 0 || ino >= fs->inode_count) return KFS_ECORRUPT;
    uint32_t ag = (uint32_t)(ino / fs->ipg), bit = (uint32_t)(ino % fs->ipg);
    struct kfs_buf *ib, *hb;
    int r = kfs_bread(fs, kfs_ag_base(fs, ag) + 2, KFS_BT_IBITMAP, ag, &ib);
    if (r < 0) return r;
    if ((r = ag_hdr(fs, ag, &hb)) < 0) { kfs_brelse(fs, ib); return r; }
    struct kfs_dag *d = (struct kfs_dag *)hb->data;
    if (!kfs_bit_test(ib->data + 32, bit) || (was_dir && d->used_dirs == 0)) {
        kfs_brelse(fs, hb); kfs_brelse(fs, ib);
        return KFS_ECORRUPT;
    }
    if ((r = kfs_tx_dirty(fs, ib)) < 0 || (r = kfs_tx_dirty(fs, hb)) < 0) {
        kfs_brelse(fs, hb); kfs_brelse(fs, ib);
        return r;
    }
    kfs_bit_clr(ib->data + 32, bit);
    d->free_inodes++;
    if (was_dir) d->used_dirs--;
    fs->ag_free_inodes[ag] = d->free_inodes;
    fs->ag_dirs[ag] = d->used_dirs;
    kfs_brelse(fs, hb);
    kfs_brelse(fs, ib);
    return 0;
}
