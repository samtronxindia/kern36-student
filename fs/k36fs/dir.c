/* K36FS - directories: extendible hashing.
 *
 * A directory is a file of journalled metadata blocks:
 *
 *   logical 0          header: global depth G, leaf count, entry count, and the index
 *                      (2^G leaf numbers) inline while G <= 9
 *   logical 1..n       leaves: packed variable-length entries, each with its 62-bit hash
 *   logical 2^30 + k   index blocks, only when G > 9 (sparse region of the same file)
 *
 * The top G bits of a name's hash select an index slot, which names a leaf. A leaf has a
 * local depth L <= G and holds exactly the names whose top L hash bits equal its prefix, so
 * 2^(G-L) slots point at it. When a leaf is full it splits on the next hash bit (L+1),
 * doubling the index first if L == G. Lookup therefore reads the header (or one index block)
 * and one leaf regardless of directory size. (Extendible hashing: Fagin et al., 1979.)
 *
 * readdir walks leaves in hash order and, inside a leaf, picks the smallest hash >= the
 * resume point. The cookie is (hash + 3), so it names a position in hash space, not a
 * physical slot: splits, inserts and deletes of other names never move it. Cookies 0/1/2
 * are ".", ".." and "start of real entries". Names whose 62-bit hashes collide cannot
 * coexist in one directory (KFS_EEXIST); with n names the chance is about n^2 / 2^63.
 *
 * Leaves never merge and directories never shrink (like ext4); an empty directory is two
 * blocks. Entries are kept packed, so a leaf needs no free-space management.
 */
#include "kfs_internal.h"

uint8_t kfs_mode_ftype(uint32_t mode) {
    switch (mode & KFS_S_IFMT) {
    case KFS_S_IFDIR: return KFS_FT_DIR;
    case KFS_S_IFLNK: return KFS_FT_LNK;
    default:          return KFS_FT_REG;
    }
}

static uint32_t hprefix(uint64_t h, uint32_t depth) {
    return depth ? (uint32_t)(h >> (KFS_HASH_BITS - depth)) : 0;
}

int kfs_dir_map(struct kfs_fs *fs, struct kfs_iref *dir, uint64_t lblk, uint64_t *pblk) {
    uint64_t run;
    int e = kfs_xmap(fs, dir, lblk, pblk, &run);
    if (e < 0) return e;
    return *pblk ? 0 : KFS_ECORRUPT;
}

static int dir_hdr(struct kfs_fs *fs, struct kfs_iref *dir, struct kfs_buf **out) {
    uint64_t p;
    int e = kfs_dir_map(fs, dir, 0, &p);
    if (e < 0) return e;
    if ((e = kfs_bread(fs, p, KFS_BT_DIRHDR, dir->ino, out)) < 0) return e;
    const struct kfs_ddirhdr *h = (const struct kfs_ddirhdr *)(*out)->data;
    if (h->global_depth > KFS_DIR_MAX_DEPTH || h->nleaves == 0 || h->nleaves > KFS_DIR_MAX_LEAVES) {
        kfs_brelse(fs, *out);
        *out = 0;
        return KFS_ECORRUPT;
    }
    return 0;
}

/* Index slot access. Inline while depth <= 9, else in index blocks. */
static int idx_block(struct kfs_fs *fs, struct kfs_iref *dir, uint32_t slot, struct kfs_buf **out) {
    uint64_t p;
    int e = kfs_dir_map(fs, dir, KFS_DIR_INDEX_BASE + slot / KFS_DIR_IDX_PER_BLOCK, &p);
    if (e < 0) return e;
    return kfs_bread(fs, p, KFS_BT_DIRIDX, dir->ino, out);
}

int kfs_dir_index_get(struct kfs_fs *fs, struct kfs_iref *dir, struct kfs_buf *hb, uint32_t slot,
                      uint32_t *leaf) {
    const struct kfs_ddirhdr *h = (const struct kfs_ddirhdr *)hb->data;
    if (slot >= (1u << h->global_depth)) return KFS_ECORRUPT;
    if (h->global_depth <= KFS_DIR_INLINE_DEPTH) {
        *leaf = h->index[slot];
    } else {
        struct kfs_buf *b;
        int e = idx_block(fs, dir, slot, &b);
        if (e < 0) return e;
        *leaf = ((const uint32_t *)(b->data + 32))[slot % KFS_DIR_IDX_PER_BLOCK];
        kfs_brelse(fs, b);
    }
    if (*leaf == 0 || *leaf > h->nleaves) return KFS_ECORRUPT;
    return 0;
}

/* Set slot in an index of depth `depth` (external blocks must exist). */
static int index_set(struct kfs_fs *fs, struct kfs_iref *dir, struct kfs_buf *hb, uint32_t depth,
                     uint32_t slot, uint32_t leaf) {
    struct kfs_ddirhdr *h = (struct kfs_ddirhdr *)hb->data;
    int e;
    if (depth <= KFS_DIR_INLINE_DEPTH) {
        if ((e = kfs_tx_dirty(fs, hb)) < 0) return e;
        h->index[slot] = leaf;
        return 0;
    }
    struct kfs_buf *b;
    if ((e = idx_block(fs, dir, slot, &b)) < 0) return e;
    if ((e = kfs_tx_dirty(fs, b)) == 0)
        ((uint32_t *)(b->data + 32))[slot % KFS_DIR_IDX_PER_BLOCK] = leaf;
    kfs_brelse(fs, b);
    return e;
}

static int dir_leaf(struct kfs_fs *fs, struct kfs_iref *dir, uint32_t leafno, struct kfs_buf **out) {
    uint64_t p;
    int e = kfs_dir_map(fs, dir, leafno, &p);
    if (e < 0) return e;
    if ((e = kfs_bread(fs, p, KFS_BT_DIRLEAF, dir->ino, out)) < 0) return e;
    /* Structural check of the packed entry list; cheap compared to the I/O it protects. */
    const struct kfs_ddirleaf *l = (const struct kfs_ddirleaf *)(*out)->data;
    uint32_t off = 0, n = 0;
    int bad = l->used > KFS_DIRLEAF_SPACE || l->local_depth > KFS_DIR_MAX_DEPTH ||
              (l->local_depth < 32 && (uint64_t)l->prefix >= (1ull << l->local_depth));
    while (!bad && off < l->used) {
        const struct kfs_ddirent *de = (const struct kfs_ddirent *)((*out)->data + 0x30 + off);
        if (l->used - off < 20 || de->rec_len != KFS_DIRENT_RECLEN(de->name_len) ||
            de->rec_len > l->used - off || de->name_len == 0 ||
            hprefix(de->hash, l->local_depth) != l->prefix || de->hash >> KFS_HASH_BITS ||
            de->ino == 0 || de->ino >= fs->inode_count || de->ftype < KFS_FT_REG || de->ftype > KFS_FT_LNK)
            bad = 1;
        off += de->rec_len;
        n++;
    }
    if (bad || n != l->count) {
        kfs_log("k36fs: corrupt directory leaf %llu of inode %llu\n", (unsigned long long)p,
                (unsigned long long)dir->ino);
        kfs_brelse(fs, *out);
        *out = 0;
        return KFS_ECORRUPT;
    }
    return 0;
}

/* Leaf responsible for hash h, checked against the index slot that led to it. */
static int leaf_for(struct kfs_fs *fs, struct kfs_iref *dir, struct kfs_buf *hb, uint64_t h,
                    uint32_t *leafno, struct kfs_buf **out) {
    const struct kfs_ddirhdr *hd = (const struct kfs_ddirhdr *)hb->data;
    uint32_t gd = hd->global_depth, slot = hprefix(h, gd);
    int e = kfs_dir_index_get(fs, dir, hb, slot, leafno);
    if (e < 0) return e;
    if ((e = dir_leaf(fs, dir, *leafno, out)) < 0) return e;
    const struct kfs_ddirleaf *l = (const struct kfs_ddirleaf *)(*out)->data;
    if (l->local_depth > gd || (slot >> (gd - l->local_depth)) != l->prefix) {
        kfs_brelse(fs, *out);
        *out = 0;
        return KFS_ECORRUPT;
    }
    return 0;
}

static struct kfs_ddirent *leaf_find(struct kfs_buf *lb, uint64_t h, const char *name, size_t len,
                                     uint32_t *off_out) {
    const struct kfs_ddirleaf *l = (const struct kfs_ddirleaf *)lb->data;
    for (uint32_t off = 0; off < l->used;) {
        struct kfs_ddirent *de = (struct kfs_ddirent *)(lb->data + 0x30 + off);
        if (de->hash == h && de->name_len == len && memcmp(de->name, name, len) == 0) {
            if (off_out) *off_out = off;
            return de;
        }
        off += de->rec_len;
    }
    return 0;
}

int kfs_dir_lookup(struct kfs_fs *fs, struct kfs_iref *dir, const char *name, size_t len,
                   kfs_ino_t *ino, uint8_t *ftype) {
    uint64_t h = kfs_name_hash(fs->hash_seed, name, len);
    struct kfs_buf *hb, *lb;
    uint32_t leafno;
    int e = dir_hdr(fs, dir, &hb);
    if (e < 0) return e;
    e = leaf_for(fs, dir, hb, h, &leafno, &lb);
    kfs_brelse(fs, hb);
    if (e < 0) return e;
    struct kfs_ddirent *de = leaf_find(lb, h, name, len, 0);
    if (de) {
        *ino = de->ino;
        if (ftype) *ftype = de->ftype;
    }
    kfs_brelse(fs, lb);
    return de ? 0 : KFS_ENOENT;
}

int kfs_dir_nentries(struct kfs_fs *fs, struct kfs_iref *dir, uint64_t *n) {
    struct kfs_buf *hb;
    int e = dir_hdr(fs, dir, &hb);
    if (e < 0) return e;
    *n = ((const struct kfs_ddirhdr *)hb->data)->nentries;
    kfs_brelse(fs, hb);
    return 0;
}

/* Allocate and map a new directory block at lblk. */
static int dir_newblock(struct kfs_fs *fs, struct kfs_iref *dir, uint32_t lblk, int type,
                        struct kfs_buf **out) {
    uint64_t p;
    uint32_t got;
    int e = kfs_alloc_map(fs, dir, lblk, 1, &p, &got);
    if (e < 0) return e;
    return kfs_bnew(fs, p, type, dir->ino, out);
}

int kfs_dir_init(struct kfs_fs *fs, struct kfs_iref *dir) {
    struct kfs_buf *hb, *lb;
    int e = dir_newblock(fs, dir, 0, KFS_BT_DIRHDR, &hb);
    if (e < 0) return e;
    if ((e = dir_newblock(fs, dir, 1, KFS_BT_DIRLEAF, &lb)) < 0) { kfs_brelse(fs, hb); return e; }
    struct kfs_ddirhdr *h = (struct kfs_ddirhdr *)hb->data;
    h->global_depth = 0;
    h->nleaves = 1;
    h->index[0] = 1;
    /* leaf: local depth 0, prefix 0, empty (bnew zeroed it) */
    kfs_brelse(fs, lb);
    kfs_brelse(fs, hb);
    if ((e = kfs_idirty(fs, dir)) < 0) return e;
    dir->di->size = 2ull * KFS_BS;
    return 0;
}

/* Double the index: slot i of the new index takes slot i/2 of the old one. Walking down from
 * the top never overwrites a slot that is still to be read (i/2 <= i). */
static int dir_double(struct kfs_fs *fs, struct kfs_iref *dir, struct kfs_buf *hb) {
    struct kfs_ddirhdr *h = (struct kfs_ddirhdr *)hb->data;
    uint32_t gd = h->global_depth, ngd = gd + 1, n = 1u << ngd;
    int e;
    if (ngd > KFS_DIR_MAX_DEPTH) return KFS_ENOSPC;
    if ((e = kfs_tx_dirty(fs, hb)) < 0) return e;
    if (ngd > KFS_DIR_INLINE_DEPTH) {
        for (uint32_t k = 0; k < (n + KFS_DIR_IDX_PER_BLOCK - 1) / KFS_DIR_IDX_PER_BLOCK; k++) {
            uint64_t p, run;
            if ((e = kfs_xmap(fs, dir, KFS_DIR_INDEX_BASE + k, &p, &run)) < 0) return e;
            if (p) continue;
            struct kfs_buf *ib;
            if ((e = dir_newblock(fs, dir, KFS_DIR_INDEX_BASE + k, KFS_BT_DIRIDX, &ib)) < 0) return e;
            kfs_brelse(fs, ib);
        }
    }
    for (uint32_t i = n; i-- > 0;) {
        uint32_t leaf;
        if (gd <= KFS_DIR_INLINE_DEPTH) leaf = h->index[i >> 1];
        else if ((e = kfs_dir_index_get(fs, dir, hb, i >> 1, &leaf)) < 0) return e;
        if ((e = index_set(fs, dir, hb, ngd, i, leaf)) < 0) return e;
    }
    if (ngd == KFS_DIR_INLINE_DEPTH + 1) memset(h->index, 0, sizeof h->index);
    h->global_depth = ngd;
    return 0;
}

/* Split leaf `leafno` (local depth < global depth) on its next hash bit. */
static int dir_split(struct kfs_fs *fs, struct kfs_iref *dir, struct kfs_buf *hb, uint32_t leafno,
                     struct kfs_buf *lb) {
    struct kfs_ddirhdr *h = (struct kfs_ddirhdr *)hb->data;
    struct kfs_ddirleaf *ol = (struct kfs_ddirleaf *)lb->data;
    uint32_t gd = h->global_depth, ld = ol->local_depth + 1;
    if (h->nleaves >= KFS_DIR_MAX_LEAVES) return KFS_ENOSPC;
    uint32_t newno = h->nleaves + 1;
    struct kfs_buf *nb;
    int e;
    if ((e = kfs_tx_dirty(fs, hb)) < 0 || (e = kfs_tx_dirty(fs, lb)) < 0) return e;
    if ((e = dir_newblock(fs, dir, newno, KFS_BT_DIRLEAF, &nb)) < 0) return e;
    h->nleaves = newno;
    if ((e = kfs_idirty(fs, dir)) < 0) { kfs_brelse(fs, nb); return e; }
    dir->di->size = (uint64_t)(newno + 1) * KFS_BS;

    uint8_t *tmp = kfs_malloc(KFS_DIRLEAF_SPACE);
    if (!tmp) { kfs_brelse(fs, nb); return KFS_ENOMEM; }
    struct kfs_ddirleaf *nl = (struct kfs_ddirleaf *)nb->data;
    uint32_t p0 = ol->prefix << 1, p1 = p0 | 1u;
    uint32_t keep_used = 0, keep_n = 0;
    nl->used = 0; nl->count = 0;
    for (uint32_t off = 0; off < ol->used;) {
        struct kfs_ddirent *de = (struct kfs_ddirent *)(lb->data + 0x30 + off);
        uint16_t rl = de->rec_len;
        if (hprefix(de->hash, ld) == p1) {
            memcpy(nb->data + 0x30 + nl->used, de, rl);
            nl->used = (uint16_t)(nl->used + rl);
            nl->count++;
        } else {
            memcpy(tmp + keep_used, de, rl);
            keep_used += rl;
            keep_n++;
        }
        off += rl;
    }
    memset(lb->data + 0x30, 0, KFS_DIRLEAF_SPACE);
    memcpy(lb->data + 0x30, tmp, keep_used);
    kfs_free(tmp);
    ol->used = (uint16_t)keep_used;
    ol->count = (uint16_t)keep_n;
    ol->local_depth = ld;
    ol->prefix = p0;
    nl->local_depth = ld;
    nl->prefix = p1;
    kfs_brelse(fs, nb);
    /* Slots whose top ld bits equal p1 now point at the new leaf. */
    uint32_t span = 1u << (gd - ld);
    for (uint32_t s = p1 * span; s < (p1 + 1) * span; s++)
        if ((e = index_set(fs, dir, hb, gd, s, newno)) < 0) return e;
    (void)leafno;
    return 0;
}

int kfs_dir_add(struct kfs_fs *fs, struct kfs_iref *dir, const char *name, size_t len,
                kfs_ino_t ino, uint8_t ftype) {
    if (len == 0 || len > KFS_NAME_MAX) return KFS_EINVAL;
    uint64_t h = kfs_name_hash(fs->hash_seed, name, len);
    uint16_t rl = KFS_DIRENT_RECLEN(len);
    struct kfs_buf *hb;
    int e = dir_hdr(fs, dir, &hb);
    if (e < 0) return e;
    for (int guard = 0; guard < 64; guard++) {
        struct kfs_buf *lb;
        uint32_t leafno;
        if ((e = leaf_for(fs, dir, hb, h, &leafno, &lb)) < 0) break;
        struct kfs_ddirleaf *l = (struct kfs_ddirleaf *)lb->data;
        /* Hash collision with a different name: refuse rather than corrupt cookie order. */
        for (uint32_t off = 0; off < l->used;) {
            struct kfs_ddirent *de = (struct kfs_ddirent *)(lb->data + 0x30 + off);
            if (de->hash == h) {
                kfs_brelse(fs, lb);
                kfs_brelse(fs, hb);
                return KFS_EEXIST;
            }
            off += de->rec_len;
        }
        if (l->used + rl <= KFS_DIRLEAF_SPACE) {
            if ((e = kfs_tx_dirty(fs, lb)) == 0 && (e = kfs_tx_dirty(fs, hb)) == 0) {
                struct kfs_ddirent *de = (struct kfs_ddirent *)(lb->data + 0x30 + l->used);
                memset(de, 0, rl);
                de->ino = ino;
                de->hash = h;
                de->name_len = (uint8_t)len;
                de->ftype = ftype;
                de->rec_len = rl;
                memcpy(de->name, name, len);
                l->used = (uint16_t)(l->used + rl);
                l->count++;
                ((struct kfs_ddirhdr *)hb->data)->nentries++;
            }
            kfs_brelse(fs, lb);
            kfs_brelse(fs, hb);
            return e;
        }
        struct kfs_ddirhdr *hd = (struct kfs_ddirhdr *)hb->data;
        if (l->local_depth == hd->global_depth) e = dir_double(fs, dir, hb);
        else e = dir_split(fs, dir, hb, leafno, lb);
        kfs_brelse(fs, lb);
        if (e < 0) break;
    }
    kfs_brelse(fs, hb);
    return e < 0 ? e : KFS_ENOSPC;
}

static int dir_modify(struct kfs_fs *fs, struct kfs_iref *dir, const char *name, size_t len,
                      int remove, kfs_ino_t ino, uint8_t ftype) {
    uint64_t h = kfs_name_hash(fs->hash_seed, name, len);
    struct kfs_buf *hb, *lb;
    uint32_t leafno, off;
    int e = dir_hdr(fs, dir, &hb);
    if (e < 0) return e;
    if ((e = leaf_for(fs, dir, hb, h, &leafno, &lb)) < 0) { kfs_brelse(fs, hb); return e; }
    struct kfs_ddirent *de = leaf_find(lb, h, name, len, &off);
    if (!de) e = KFS_ENOENT;
    else if ((e = kfs_tx_dirty(fs, lb)) == 0) {
        struct kfs_ddirleaf *l = (struct kfs_ddirleaf *)lb->data;
        if (remove) {
            if ((e = kfs_tx_dirty(fs, hb)) == 0) {
                uint16_t rl = de->rec_len;
                memmove(lb->data + 0x30 + off, lb->data + 0x30 + off + rl, l->used - off - rl);
                l->used = (uint16_t)(l->used - rl);
                memset(lb->data + 0x30 + l->used, 0, rl);
                l->count--;
                ((struct kfs_ddirhdr *)hb->data)->nentries--;
            }
        } else {
            de->ino = ino;
            de->ftype = ftype;
        }
    }
    kfs_brelse(fs, lb);
    kfs_brelse(fs, hb);
    return e;
}

int kfs_dir_remove(struct kfs_fs *fs, struct kfs_iref *dir, const char *name, size_t len) {
    return dir_modify(fs, dir, name, len, 1, 0, 0);
}

int kfs_dir_retarget(struct kfs_fs *fs, struct kfs_iref *dir, const char *name, size_t len,
                     kfs_ino_t ino, uint8_t ftype) {
    return dir_modify(fs, dir, name, len, 0, ino, ftype);
}

int kfs_dir_next(struct kfs_fs *fs, struct kfs_iref *dir, uint64_t h, struct kfs_dentry_out *out) {
    struct kfs_buf *hb;
    int e = dir_hdr(fs, dir, &hb);
    if (e < 0) return e;
    int found = 0;
    while (h < (1ull << KFS_HASH_BITS)) {
        struct kfs_buf *lb;
        uint32_t leafno;
        if ((e = leaf_for(fs, dir, hb, h, &leafno, &lb)) < 0) break;
        const struct kfs_ddirleaf *l = (const struct kfs_ddirleaf *)lb->data;
        const struct kfs_ddirent *best = 0;
        for (uint32_t off = 0; off < l->used;) {
            const struct kfs_ddirent *de = (const struct kfs_ddirent *)(lb->data + 0x30 + off);
            if (de->hash >= h && (!best || de->hash < best->hash)) best = de;
            off += de->rec_len;
        }
        if (best) {
            out->ino = best->ino;
            out->hash = best->hash;
            out->ftype = best->ftype;
            out->name_len = best->name_len;
            memcpy(out->name, best->name, best->name_len);
            out->name[best->name_len] = 0;
            found = 1;
            kfs_brelse(fs, lb);
            break;
        }
        /* Nothing at or after h in this leaf: continue at the start of the next leaf's range. */
        uint64_t next = (uint64_t)(l->prefix + 1ull) << (KFS_HASH_BITS - l->local_depth);
        kfs_brelse(fs, lb);
        if (next <= h) { e = KFS_ECORRUPT; break; }
        h = next;
    }
    kfs_brelse(fs, hb);
    return e < 0 ? e : found;
}
