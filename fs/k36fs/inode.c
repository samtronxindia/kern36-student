/* K36FS - inodes and the extent tree.
 *
 * Inodes are 256-byte slots in each AG's inode table: inode number n lives in AG n / ipg,
 * slot n % ipg. Each inode carries its own number and a CRC32C seeded with that number, so a
 * slot copied to the wrong place is detected. Checksums of modified inodes are recomputed
 * when the transaction is sealed (journal.c), never by callers.
 *
 * File mapping is a B+tree of extents (logical block, length, physical block). The root
 * lives in the inode (up to 7 entries); deeper nodes are 4 KiB blocks holding 253 entries.
 * All leaves are at the same depth. Every walk is iterative with an explicit path array, so
 * stack use is bounded no matter how deep the tree is (depth <= 5).
 *
 * Index entry keys: entry i (i > 0) is <= every logical block in child i and > every logical
 * block in child i-1. Entry 0's key is not relied on (lookups below it go to child 0).
 */
#include "kfs_internal.h"

uint64_t kfs_now(struct kfs_fs *fs) { return fs->clock ? fs->clock() : 0; }

static uint64_t ino_block(struct kfs_fs *fs, kfs_ino_t ino, uint32_t *slot) {
    uint32_t ag = (uint32_t)(ino / fs->ipg), idx = (uint32_t)(ino % fs->ipg);
    *slot = idx % KFS_INODES_PER_BLOCK;
    return kfs_ag_base(fs, ag) + KFS_AG_META_BLOCKS + idx / KFS_INODES_PER_BLOCK;
}

static int is_zero(const void *p, size_t n) {
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++) if (b[i]) return 0;
    return 1;
}

int kfs_xroot_valid(const struct kfs_dinode *di) {
    const struct kfs_xhdr *h = (const struct kfs_xhdr *)di->data;
    return h->magic == KFS_XMAGIC && h->max == KFS_XROOT_MAX && h->count <= h->max &&
           h->depth <= KFS_XMAXDEPTH;
}

static int inode_sane(struct kfs_fs *fs, const struct kfs_dinode *di) {
    uint32_t t = di->mode & KFS_S_IFMT;
    if (di->mode == 0) return 1;                 /* free slot */
    if (t != KFS_S_IFREG && t != KFS_S_IFDIR && t != KFS_S_IFLNK) return 0;
    if (di->iflags & ~KFS_IFL_KNOWN) return 0;
    if (di->iflags & KFS_IFL_INLINE) {
        if (t != KFS_S_IFLNK || di->size > KFS_INLINE_MAX) return 0;
    } else if (!kfs_xroot_valid(di)) {
        return 0;
    }
    if (t == KFS_S_IFDIR && (di->parent == 0 || di->parent >= fs->inode_count)) return 0;
    if (di->size > KFS_MAX_FILE_SIZE) return 0;
    return 1;
}

int kfs_iget(struct kfs_fs *fs, kfs_ino_t ino, struct kfs_iref *r) {
    r->b = 0; r->di = 0; r->ino = ino;
    if (ino == 0 || ino >= fs->inode_count) return KFS_ENOENT;
    uint32_t slot;
    struct kfs_buf *b;
    int e = kfs_bread(fs, ino_block(fs, ino, &slot), KFS_BT_ITABLE, KFS_OWNER_ANY, &b);
    if (e < 0) return e;
    struct kfs_dinode *di = (struct kfs_dinode *)(b->data + slot * KFS_INODE_SIZE);
    if (!(b->islot_ok & (1u << slot))) {
        if (is_zero(di, KFS_INODE_SIZE)) { kfs_brelse(fs, b); return KFS_ENOENT; }
        if (di->ino != ino || di->csum != kfs_inode_csum(fs->csum_seed, ino, di) ||
            !inode_sane(fs, di)) {
            kfs_log("k36fs: corrupt inode %llu\n", (unsigned long long)ino);
            kfs_brelse(fs, b);
            return KFS_ECORRUPT;
        }
        b->islot_ok |= (uint16_t)(1u << slot);
    }
    if (di->mode == 0) { kfs_brelse(fs, b); return KFS_ENOENT; }
    r->b = b;
    r->di = di;
    return 0;
}

void kfs_iput(struct kfs_fs *fs, struct kfs_iref *r) {
    if (r->b) kfs_brelse(fs, r->b);
    r->b = 0;
    r->di = 0;
}

int kfs_idirty(struct kfs_fs *fs, struct kfs_iref *r) {
    int e = kfs_tx_dirty(fs, r->b);
    if (e < 0) return e;
    uint32_t slot = (uint32_t)((r->ino % fs->ipg) % KFS_INODES_PER_BLOCK);
    r->b->islot_mod |= (uint16_t)(1u << slot);
    r->b->islot_ok |= (uint16_t)(1u << slot);
    r->di->version++;
    return 0;
}

/* Initialise a freshly allocated inode slot. */
int kfs_inode_init(struct kfs_fs *fs, kfs_ino_t ino, uint32_t mode, struct kfs_iref *r) {
    uint32_t slot;
    struct kfs_buf *b;
    r->b = 0; r->di = 0; r->ino = ino;
    int e = kfs_bread(fs, ino_block(fs, ino, &slot), KFS_BT_ITABLE, KFS_OWNER_ANY, &b);
    if (e < 0) return e;
    struct kfs_dinode *di = (struct kfs_dinode *)(b->data + slot * KFS_INODE_SIZE);
    uint32_t gen = (uint32_t)(ino * 2654435761u) ^ 0x5A5A5A5Au;
    if (!is_zero(di, KFS_INODE_SIZE) && di->ino == ino &&
        di->csum == kfs_inode_csum(fs->csum_seed, ino, di)) {
        if (di->mode != 0) {
            kfs_log("k36fs: inode %llu is free in the bitmap but in use\n", (unsigned long long)ino);
            kfs_brelse(fs, b);
            return KFS_ECORRUPT;
        }
        gen = di->generation + 1;
    }
    r->b = b;
    r->di = di;
    if ((e = kfs_idirty(fs, r)) < 0) { kfs_iput(fs, r); return e; }
    memset(di, 0, KFS_INODE_SIZE);
    uint64_t now = kfs_now(fs);
    di->mode = (uint16_t)mode;
    di->ino = ino;
    di->generation = gen;
    di->atime_ns = di->mtime_ns = di->ctime_ns = di->crtime_ns = now;
    struct kfs_xhdr *h = (struct kfs_xhdr *)di->data;
    h->magic = KFS_XMAGIC;
    h->max = KFS_XROOT_MAX;
    return 0;
}

/* ------------------------------------------------------------------ extent tree */

#define XENT(h) ((struct kfs_xent *)((struct kfs_xhdr *)(h) + 1))
#define XIDX(h) ((struct kfs_xidx *)((struct kfs_xhdr *)(h) + 1))

struct xlevel { struct kfs_buf *b; struct kfs_xhdr *h; int idx; };
struct xpath { uint32_t depth; struct xlevel lv[KFS_XMAXDEPTH + 1]; };

static struct kfs_xhdr *iroot(struct kfs_iref *ir) { return (struct kfs_xhdr *)ir->di->data; }

static int node_ok(struct kfs_xhdr *h, uint32_t max, uint32_t depth) {
    return h->magic == KFS_XMAGIC && h->max == max && h->count <= max && h->depth == depth;
}

static int pblk_ok(struct kfs_fs *fs, uint64_t pblk, uint64_t len) {
    return pblk >= fs->ag_start && len <= fs->block_count && pblk <= fs->block_count - len;
}

static void path_release(struct kfs_fs *fs, struct xpath *p) {
    for (uint32_t i = 1; i <= p->depth; i++) {
        if (p->lv[i].b) kfs_brelse(fs, p->lv[i].b);
        p->lv[i].b = 0;
    }
}

static int idx_search(struct kfs_xhdr *h, uint32_t lblk) {
    int lo = 0, hi = (int)h->count - 1, res = 0;
    struct kfs_xidx *x = XIDX(h);
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (x[mid].lblk <= lblk) { res = mid; lo = mid + 1; } else hi = mid - 1;
    }
    return res;
}

static int leaf_search(struct kfs_xhdr *h, uint32_t lblk) {
    int lo = 0, hi = (int)h->count - 1, res = -1;
    struct kfs_xent *e = XENT(h);
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (e[mid].lblk <= lblk) { res = mid; lo = mid + 1; } else hi = mid - 1;
    }
    return res;
}

/* Walk from the root to the leaf covering lblk (or the rightmost leaf). */
static int path_walk(struct kfs_fs *fs, struct kfs_iref *ir, uint32_t lblk, int rightmost,
                     struct xpath *p) {
    struct kfs_xhdr *h = iroot(ir);
    p->depth = 0;
    p->lv[0].b = 0;
    p->lv[0].h = h;
    if (!node_ok(h, KFS_XROOT_MAX, h->depth) || h->depth > KFS_XMAXDEPTH) return KFS_ECORRUPT;
    uint32_t depth = h->depth;
    for (uint32_t lv = 0; lv < depth; lv++) {
        if (h->count == 0) { path_release(fs, p); return KFS_ECORRUPT; }
        int i = rightmost ? (int)h->count - 1 : idx_search(h, lblk);
        p->lv[lv].idx = i;
        uint64_t child = XIDX(h)[i].child;
        if (!pblk_ok(fs, child, 1)) { path_release(fs, p); return KFS_ECORRUPT; }
        struct kfs_buf *b;
        int e = kfs_bread(fs, child, KFS_BT_EXTENT, ir->ino, &b);
        if (e < 0) { path_release(fs, p); return e; }
        p->depth = lv + 1;
        p->lv[lv + 1].b = b;
        h = (struct kfs_xhdr *)(b->data + 32);
        p->lv[lv + 1].h = h;
        if (!node_ok(h, KFS_XNODE_MAX, depth - lv - 1)) {
            kfs_log("k36fs: bad extent node %llu in inode %llu\n", (unsigned long long)child,
                    (unsigned long long)ir->ino);
            path_release(fs, p);
            return KFS_ECORRUPT;
        }
    }
    p->depth = depth;
    p->lv[depth].idx = rightmost ? (int)h->count - 1 : leaf_search(h, lblk);
    return 0;
}

/* Make the node at path level lv writable in the running transaction. */
static int level_dirty(struct kfs_fs *fs, struct kfs_iref *ir, struct xpath *p, uint32_t lv) {
    return lv == 0 ? kfs_idirty(fs, ir) : kfs_tx_dirty(fs, p->lv[lv].b);
}

int kfs_xmap(struct kfs_fs *fs, struct kfs_iref *ir, uint64_t lblk, uint64_t *pblk, uint64_t *run) {
    struct xpath p;
    *pblk = 0;
    *run = 1;
    if (lblk > KFS_MAX_LBLK) return KFS_EFBIG;
    if (ir->di->iflags & KFS_IFL_INLINE) { *run = KFS_MAX_LBLK + 1 - lblk; return 0; }
    int e = path_walk(fs, ir, (uint32_t)lblk, 0, &p);
    if (e < 0) return e;
    struct kfs_xhdr *h = p.lv[p.depth].h;
    int i = p.lv[p.depth].idx;
    uint64_t next = KFS_MAX_LBLK + 1;
    if (i >= 0) {
        struct kfs_xent *x = &XENT(h)[i];
        uint32_t len = x->len & KFS_XLEN_MAX;
        if (len == 0 || !pblk_ok(fs, x->pblk, len)) { path_release(fs, &p); return KFS_ECORRUPT; }
        if (lblk < (uint64_t)x->lblk + len) {
            *pblk = x->pblk + (lblk - x->lblk);
            *run = (uint64_t)x->lblk + len - lblk;
            path_release(fs, &p);
            return 0;
        }
    }
    /* A hole: it ends at the next extent in this leaf, or at the next subtree's key. */
    if (i + 1 < (int)h->count) {
        next = XENT(h)[i + 1].lblk;
    } else {
        for (int lv = (int)p.depth - 1; lv >= 0; lv--) {
            struct kfs_xhdr *ph = p.lv[lv].h;
            if (p.lv[lv].idx + 1 < (int)ph->count) { next = XIDX(ph)[p.lv[lv].idx + 1].lblk; break; }
        }
    }
    path_release(fs, &p);
    if (next <= lblk) return KFS_ECORRUPT;
    *run = next - lblk;
    return 0;
}

static int new_node(struct kfs_fs *fs, struct kfs_iref *ir, uint64_t goal, struct kfs_buf **out) {
    uint64_t blk;
    uint32_t got;
    int e = kfs_balloc(fs, goal, 1, &blk, &got);
    if (e < 0) return e;
    if ((e = kfs_bnew(fs, blk, KFS_BT_EXTENT, ir->ino, out)) < 0) return e;
    if ((e = kfs_idirty(fs, ir)) < 0) { kfs_brelse(fs, *out); return e; }
    ir->di->blocks++;
    return 0;
}

static uint32_t first_key(struct kfs_xhdr *h) {
    return h->depth ? XIDX(h)[0].lblk : XENT(h)[0].lblk;
}

int kfs_xinsert(struct kfs_fs *fs, struct kfs_iref *ir, uint32_t lblk, uint64_t pblk, uint32_t len) {
    if (len == 0 || len > KFS_XLEN_MAX || (uint64_t)lblk + len > KFS_MAX_LBLK + 1) return KFS_EINVAL;
    if (ir->di->iflags & KFS_IFL_INLINE) return KFS_EINVAL;
    uint64_t goal = kfs_ag_first_data(fs, (uint32_t)(ir->ino / fs->ipg));
    for (int attempt = 0; attempt < 4 * (int)KFS_XMAXDEPTH + 8; attempt++) {
        struct xpath p;
        int e = path_walk(fs, ir, lblk, 0, &p);
        if (e < 0) return e;
        uint32_t d = p.depth;
        struct kfs_xhdr *h = p.lv[d].h;
        int i = p.lv[d].idx;
        struct kfs_xent *x = XENT(h);
        if (i >= 0 && (uint64_t)x[i].lblk + (x[i].len & KFS_XLEN_MAX) > lblk) {
            path_release(fs, &p);
            return KFS_ECORRUPT;    /* already mapped: callers only fill holes */
        }
        if (i + 1 < (int)h->count && x[i + 1].lblk < (uint64_t)lblk + len) {
            path_release(fs, &p);
            return KFS_ECORRUPT;
        }
        /* Extend the left neighbour if logically and physically contiguous. */
        if (i >= 0 && x[i].lblk + x[i].len == lblk && x[i].pblk + x[i].len == pblk &&
            (uint64_t)x[i].len + len <= KFS_XLEN_MAX) {
            if ((e = level_dirty(fs, ir, &p, d)) == 0) x[i].len += len;
            path_release(fs, &p);
            return e;
        }
        if (h->count < h->max) {
            if ((e = level_dirty(fs, ir, &p, d)) == 0) {
                memmove(&x[i + 2], &x[i + 1], sizeof(*x) * (h->count - (uint32_t)(i + 1)));
                x[i + 1].lblk = lblk;
                x[i + 1].len = len;
                x[i + 1].pblk = pblk;
                h->count++;
            }
            path_release(fs, &p);
            return e;
        }
        /* Full leaf: split the lowest full node whose parent has room, or grow the root. */
        uint32_t lv = d;
        while (lv > 0 && p.lv[lv - 1].h->count == p.lv[lv - 1].h->max) lv--;
        if (d > 0) goal = p.lv[d].b->blk;
        struct kfs_buf *nb;
        if (lv == 0) {
            struct kfs_xhdr *root = iroot(ir);
            if (root->depth >= KFS_XMAXDEPTH) { path_release(fs, &p); return KFS_EFBIG; }
            if ((e = new_node(fs, ir, goal, &nb)) < 0) { path_release(fs, &p); return e; }
            struct kfs_xhdr *nh = (struct kfs_xhdr *)(nb->data + 32);
            nh->magic = KFS_XMAGIC;
            nh->max = KFS_XNODE_MAX;
            nh->depth = root->depth;
            nh->count = root->count;
            memcpy(nh + 1, root + 1, 16u * root->count);
            uint32_t k = first_key(nh);
            /* (inode already dirty from new_node) */
            root->depth++;
            root->count = 1;
            XIDX(root)[0].lblk = k;
            XIDX(root)[0].reserved = 0;
            XIDX(root)[0].child = nb->blk;
        } else {
            struct kfs_xhdr *oh = p.lv[lv].h, *ph = p.lv[lv - 1].h;
            int pi = p.lv[lv - 1].idx;
            if ((e = level_dirty(fs, ir, &p, lv)) < 0 || (e = level_dirty(fs, ir, &p, lv - 1)) < 0 ||
                (e = new_node(fs, ir, goal, &nb)) < 0) {
                path_release(fs, &p);
                return e;
            }
            struct kfs_xhdr *nh = (struct kfs_xhdr *)(nb->data + 32);
            /* Appending at the right edge (the common case) splits off only the last entry
             * so sequentially written files keep full nodes; otherwise split in half. */
            uint32_t keep = (lv == d && i == (int)oh->count - 1 &&
                             pi == (int)ph->count - 1) ? oh->count - 1 : oh->count / 2;
            nh->magic = KFS_XMAGIC;
            nh->max = KFS_XNODE_MAX;
            nh->depth = oh->depth;
            nh->count = (uint16_t)(oh->count - keep);
            memcpy(nh + 1, (uint8_t *)(oh + 1) + 16u * keep, 16u * nh->count);
            oh->count = (uint16_t)keep;
            struct kfs_xidx *px = XIDX(ph);
            memmove(&px[pi + 2], &px[pi + 1], sizeof(*px) * (ph->count - (uint32_t)(pi + 1)));
            px[pi + 1].lblk = first_key(nh);
            px[pi + 1].reserved = 0;
            px[pi + 1].child = nb->blk;
            ph->count++;
        }
        kfs_brelse(fs, nb);
        path_release(fs, &p);
    }
    return KFS_ECORRUPT;
}

int kfs_xtrim(struct kfs_fs *fs, struct kfs_iref *ir, uint64_t from, uint32_t budget, int *more) {
    int meta = (ir->di->mode & KFS_S_IFMT) != KFS_S_IFREG;
    *more = 0;
    if (ir->di->iflags & KFS_IFL_INLINE) return 0;
    while (budget > 0) {
        struct xpath p;
        int e = path_walk(fs, ir, 0, 1, &p);
        if (e < 0) return e;
        uint32_t d = p.depth;
        struct kfs_xhdr *h = p.lv[d].h;
        if (h->count > 0) {
            struct kfs_xent *x = &XENT(h)[h->count - 1];
            uint32_t len = x->len & KFS_XLEN_MAX;
            if ((uint64_t)x->lblk + len <= from) { path_release(fs, &p); return 0; }
            if (len == 0 || !pblk_ok(fs, x->pblk, len)) { path_release(fs, &p); return KFS_ECORRUPT; }
            if ((e = level_dirty(fs, ir, &p, d)) < 0 || (e = kfs_idirty(fs, ir)) < 0) {
                path_release(fs, &p);
                return e;
            }
            uint32_t keep = x->lblk >= from ? 0 : (uint32_t)(from - x->lblk);
            /* Directory and symlink blocks are journalled metadata: freeing them costs a
             * revoke record each, so their budget counts blocks, not extents. */
            if (meta && len - keep > budget) keep = len - budget;
            if ((e = kfs_bfree(fs, x->pblk + keep, len - keep, meta)) < 0) { path_release(fs, &p); return e; }
            ir->di->blocks = ir->di->blocks >= len - keep ? ir->di->blocks - (len - keep) : 0;
            budget -= meta ? len - keep : 1;
            if (keep) x->len = keep; else h->count--;
        } else if (d == 0) {
            path_release(fs, &p);
            return 0;           /* empty tree */
        }
        /* Free now-empty nodes bottom-up; they are always the rightmost child. */
        uint32_t lv = d;
        while (lv > 0 && p.lv[lv].h->count == 0) {
            uint64_t blk = p.lv[lv].b->blk;
            if ((e = level_dirty(fs, ir, &p, lv - 1)) < 0 || (e = kfs_idirty(fs, ir)) < 0) {
                path_release(fs, &p);
                return e;
            }
            p.lv[lv - 1].h->count--;
            kfs_brelse(fs, p.lv[lv].b);
            p.lv[lv].b = 0;
            if ((e = kfs_bfree(fs, blk, 1, 1)) < 0) { path_release(fs, &p); return e; }
            if (ir->di->blocks) ir->di->blocks--;
            lv--;
        }
        struct kfs_xhdr *root = iroot(ir);
        if (root->count == 0 && root->depth > 0) {
            if ((e = kfs_idirty(fs, ir)) < 0) { path_release(fs, &p); return e; }
            root->depth = 0;
        }
        path_release(fs, &p);
    }
    *more = 1;
    return 0;
}

/* Full structural walk used by fsck and the debug tool: checks ordering, depth, ranges and
 * key consistency, and reports every leaf extent and every tree node. Iterative. */
int kfs_xwalk(struct kfs_fs *fs, struct kfs_iref *ir,
              int (*leaf_cb)(void *ctx, uint64_t lblk, uint64_t pblk, uint32_t len),
              int (*node_cb)(void *ctx, uint64_t blk, uint32_t depth), void *ctx) {
    if (ir->di->iflags & KFS_IFL_INLINE) return 0;
    struct kfs_xhdr *root = iroot(ir);
    if (!node_ok(root, KFS_XROOT_MAX, root->depth) || root->depth > KFS_XMAXDEPTH) return KFS_ECORRUPT;
    struct { struct kfs_buf *b; struct kfs_xhdr *h; uint32_t i; uint64_t lo, hi; } st[KFS_XMAXDEPTH + 1];
    int sp = 0, e = 0;
    uint64_t last_end = 0;
    int have_last = 0;
    st[0].b = 0; st[0].h = root; st[0].i = 0; st[0].lo = 0; st[0].hi = KFS_MAX_LBLK + 1;
    while (sp >= 0) {
        struct kfs_xhdr *h = st[sp].h;
        if (h->depth == 0) {
            struct kfs_xent *x = XENT(h);
            for (uint32_t i = 0; i < h->count; i++) {
                uint32_t len = x[i].len;
                if (len == 0 || (len & KFS_XLEN_UNWRITTEN) || !pblk_ok(fs, x[i].pblk, len) ||
                    (uint64_t)x[i].lblk + len > KFS_MAX_LBLK + 1 ||
                    (have_last && x[i].lblk < last_end) ||
                    x[i].lblk < st[sp].lo || x[i].lblk + (uint64_t)len > st[sp].hi) {
                    e = KFS_ECORRUPT;
                    goto out;
                }
                last_end = (uint64_t)x[i].lblk + len;
                have_last = 1;
                if (leaf_cb && (e = leaf_cb(ctx, x[i].lblk, x[i].pblk, len)) < 0) goto out;
            }
            if (st[sp].b) kfs_brelse(fs, st[sp].b);
            sp--;
            continue;
        }
        if (st[sp].i >= h->count) {
            if (h->count == 0 && sp > 0) { e = KFS_ECORRUPT; goto out; }   /* empty index */
            if (st[sp].b) kfs_brelse(fs, st[sp].b);
            sp--;
            continue;
        }
        uint32_t i = st[sp].i++;
        struct kfs_xidx *xi = XIDX(h);
        if (i > 0 && xi[i].lblk <= xi[i - 1].lblk) { e = KFS_ECORRUPT; goto out; }
        if (!pblk_ok(fs, xi[i].child, 1)) { e = KFS_ECORRUPT; goto out; }
        struct kfs_buf *b;
        if ((e = kfs_bread(fs, xi[i].child, KFS_BT_EXTENT, ir->ino, &b)) < 0) goto out;
        struct kfs_xhdr *ch = (struct kfs_xhdr *)(b->data + 32);
        if (!node_ok(ch, KFS_XNODE_MAX, h->depth - 1u) || (ch->count == 0 && ch->depth == 0)) {
            kfs_brelse(fs, b);
            e = KFS_ECORRUPT;
            goto out;
        }
        if (node_cb && (e = node_cb(ctx, xi[i].child, ch->depth)) < 0) { kfs_brelse(fs, b); goto out; }
        sp++;
        st[sp].b = b;
        st[sp].h = ch;
        st[sp].i = 0;
        st[sp].lo = i > 0 ? xi[i].lblk : st[sp - 1].lo;
        st[sp].hi = i + 1 < h->count ? xi[i + 1].lblk : st[sp - 1].hi;
    }
    return 0;
out:
    for (; sp >= 0; sp--) if (st[sp].b) kfs_brelse(fs, st[sp].b);
    return e;
}

/* Allocate up to `want` blocks for logical block lblk (a hole) and map them. Goal: right
 * after the previous logical block's physical block, so files grow contiguously. */
int kfs_alloc_map(struct kfs_fs *fs, struct kfs_iref *ir, uint32_t lblk, uint32_t want,
                  uint64_t *pblk, uint32_t *got) {
    uint64_t goal = 0, prev, run;
    int e;
    if (lblk > 0 && (e = kfs_xmap(fs, ir, lblk - 1, &prev, &run)) == 0 && prev) goal = prev + 1;
    if (!goal) goal = kfs_ag_first_data(fs, (uint32_t)(ir->ino / fs->ipg));
    if ((uint64_t)lblk + want > KFS_MAX_LBLK + 1) want = (uint32_t)(KFS_MAX_LBLK + 1 - lblk);
    if ((e = kfs_balloc(fs, goal, want, pblk, got)) < 0) return e;
    if ((e = kfs_xinsert(fs, ir, lblk, *pblk, *got)) < 0) return e;   /* handle aborts */
    if ((e = kfs_idirty(fs, ir)) < 0) return e;
    ir->di->blocks += *got;
    return 0;
}
