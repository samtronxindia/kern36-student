/* K36FS - metadata block cache.
 *
 * All metadata (superblock, AG headers, bitmaps, inode tables, extent nodes, directory
 * blocks) is read and modified through this cache; file data bypasses it. A buffer is
 * pinned (cannot be evicted) while:
 *   - someone holds a reference (refcnt > 0),
 *   - it is DIRTY: modified by the running transaction (only the journal may write it),
 *   - it is CKPT: committed but its home location is stale (the checkpoint writes it),
 *   - it is REPLAY: a journal image replayed into memory on a read-only mount.
 * Everything else is clean and evicted least-recently-used first once the cache holds more
 * than max_bufs buffers. Pinned buffers may push the cache over its limit temporarily; the
 * journal sees that through kfs_cache_pressure() and commits + checkpoints, which unpins.
 *
 * Verification: the first time a block is read from disk for a given purpose its checksum,
 * magic, self block number and owner are checked (kfs_bverify). Later lookups of a cached
 * block re-check the cheap parts (type, owner) so a corrupt pointer that names a block of the
 * wrong kind is still caught. */
#include "kfs_internal.h"

uint32_t kfs_btype_magic(int type) {
    switch (type) {
    case KFS_BT_SUPER:   return KFS_MAGIC_SUPER;
    case KFS_BT_AGHDR:   return KFS_MAGIC_AGHDR;
    case KFS_BT_BBITMAP: return KFS_MAGIC_BBITMAP;
    case KFS_BT_IBITMAP: return KFS_MAGIC_IBITMAP;
    case KFS_BT_EXTENT:  return KFS_MAGIC_EXTENT;
    case KFS_BT_DIRHDR:  return KFS_MAGIC_DIRHDR;
    case KFS_BT_DIRIDX:  return KFS_MAGIC_DIRIDX;
    case KFS_BT_DIRLEAF: return KFS_MAGIC_DIRLEAF;
    case KFS_BT_SYMLINK: return KFS_MAGIC_SYMLINK;
    case KFS_BT_JSUPER:  return KFS_MAGIC_JSUPER;
    default:             return 0;
    }
}

/* Full verification of a self-describing block. Inode tables have no block header; their
 * inodes are verified one slot at a time by kfs_iget. */
int kfs_bverify(struct kfs_fs *fs, uint64_t blk, const uint8_t *data, int type, uint64_t owner) {
    const struct kfs_bhdr *h = (const struct kfs_bhdr *)data;
    if (type == KFS_BT_RAW || type == KFS_BT_ITABLE) return 0;
    if (h->magic != kfs_btype_magic(type) || h->blocknr != blk ||
        (owner != KFS_OWNER_ANY && h->owner != owner) ||
        h->csum != kfs_block_csum(fs->csum_seed, data)) {
        kfs_log("k36fs: corrupt metadata block %llu (type %d, magic %08x, csum %s)\n",
                (unsigned long long)blk, type, (unsigned)h->magic,
                h->csum == kfs_block_csum(fs->csum_seed, data) ? "ok" : "BAD");
        return KFS_ECORRUPT;
    }
    return 0;
}

int kfs_cache_init(struct kfs_fs *fs, uint32_t max_bufs) {
    struct kfs_cache *c = &fs->cache;
    uint32_t hs = 64;
    while (hs < max_bufs && hs < (1u << 20)) hs <<= 1;
    c->hash = kfs_zalloc(sizeof(*c->hash) * hs);
    if (!c->hash) return KFS_ENOMEM;
    c->hash_size = hs;
    c->max_bufs = max_bufs;
    c->nbufs = 0;
    kfs_list_init(&c->lru);
    return 0;
}

static uint32_t hslot(struct kfs_cache *c, uint64_t blk) {
    uint64_t h = blk * 0x9E3779B97F4A7C15ull;
    return (uint32_t)(h >> 32) & (c->hash_size - 1);
}

struct kfs_buf *kfs_bpeek(struct kfs_fs *fs, uint64_t blk) {
    struct kfs_cache *c = &fs->cache;
    if (!c->hash) return 0;
    for (struct kfs_buf *b = c->hash[hslot(c, blk)]; b; b = b->hnext)
        if (b->blk == blk) return b;
    return 0;
}

static int evictable(const struct kfs_buf *b) {
    return b->refcnt == 0 && !(b->flags & (KFS_B_DIRTY | KFS_B_CKPT | KFS_B_REPLAY | KFS_B_INUNDO));
}

static void buf_destroy(struct kfs_fs *fs, struct kfs_buf *b) {
    struct kfs_cache *c = &fs->cache;
    struct kfs_buf **pp = &c->hash[hslot(c, b->blk)];
    while (*pp != b) pp = &(*pp)->hnext;
    *pp = b->hnext;
    kfs_list_del(&b->lru);
    kfs_free(b->undo);
    kfs_free(b->data);
    kfs_free(b);
    c->nbufs--;
}

void kfs_cache_shrink(struct kfs_fs *fs) {
    struct kfs_cache *c = &fs->cache;
    struct kfs_link *l = c->lru.next;
    while (c->nbufs > c->max_bufs && l != &c->lru) {
        struct kfs_buf *b = kfs_container_of(l, struct kfs_buf, lru);
        l = l->next;
        if (evictable(b)) buf_destroy(fs, b);
    }
}

/* Over the limit with nothing evictable: the journal must commit and checkpoint. */
int kfs_cache_pressure(struct kfs_fs *fs) {
    return fs->cache.nbufs > fs->cache.max_bufs;
}

void kfs_cache_destroy(struct kfs_fs *fs) {
    struct kfs_cache *c = &fs->cache;
    if (!c->hash) return;
    while (!kfs_list_empty(&c->lru))
        buf_destroy(fs, kfs_container_of(c->lru.next, struct kfs_buf, lru));
    kfs_free(c->hash);
    c->hash = 0;
}

static struct kfs_buf *buf_get(struct kfs_fs *fs, uint64_t blk) {
    struct kfs_cache *c = &fs->cache;
    struct kfs_buf *b = kfs_bpeek(fs, blk);
    if (b) {
        kfs_list_del(&b->lru);              /* move to the MRU end */
        kfs_list_add_tail(&c->lru, &b->lru);
        return b;
    }
    if (c->nbufs >= c->max_bufs) kfs_cache_shrink(fs);
    b = kfs_zalloc(sizeof(*b));
    if (!b) return 0;
    b->data = kfs_malloc(KFS_BS);
    if (!b->data) { kfs_free(b); return 0; }
    b->blk = blk;
    uint32_t s = hslot(c, blk);
    b->hnext = c->hash[s];
    c->hash[s] = b;
    kfs_list_add_tail(&c->lru, &b->lru);
    c->nbufs++;
    return b;
}

int kfs_bread(struct kfs_fs *fs, uint64_t blk, int type, uint64_t owner, struct kfs_buf **out) {
    *out = 0;
    /* Never let a corrupt pointer reach the superblock or journal area as another type. */
    if (blk >= fs->block_count) return KFS_ECORRUPT;
    if (type != KFS_BT_SUPER && type != KFS_BT_JSUPER && type != KFS_BT_RAW &&
        blk < fs->ag_start) return KFS_ECORRUPT;
    struct kfs_buf *b = buf_get(fs, blk);
    if (!b) return KFS_ENOMEM;
    if (!(b->flags & KFS_B_VALID)) {
        int r = kfs_dev_read(fs, blk, 1, b->data);
        if (r < 0) return r;
        b->flags |= KFS_B_VALID;
        b->flags &= ~KFS_B_VERIFIED;
        b->islot_ok = 0;
    }
    if (type != KFS_BT_RAW) {
        if (b->flags & KFS_B_VERIFIED) {
            if (b->type != type) {
                kfs_log("k36fs: block %llu used as type %d but holds type %d\n",
                        (unsigned long long)blk, type, b->type);
                return KFS_ECORRUPT;
            }
            if (type != KFS_BT_ITABLE && owner != KFS_OWNER_ANY &&
                ((struct kfs_bhdr *)b->data)->owner != owner) {
                kfs_log("k36fs: block %llu owner mismatch\n", (unsigned long long)blk);
                return KFS_ECORRUPT;
            }
        } else {
            int r = kfs_bverify(fs, blk, b->data, type, owner);
            if (r < 0) return r;
            b->flags |= KFS_B_VERIFIED;
            b->type = (uint16_t)type;
        }
    }
    b->refcnt++;
    *out = b;
    return 0;
}

int kfs_bnew(struct kfs_fs *fs, uint64_t blk, int type, uint64_t owner, struct kfs_buf **out) {
    *out = 0;
    if (blk >= fs->block_count || blk < fs->ag_start) return KFS_ECORRUPT;
    struct kfs_buf *b = buf_get(fs, blk);
    if (!b) return KFS_ENOMEM;
    b->refcnt++;
    int r = kfs_tx_dirty(fs, b);
    if (r < 0) { b->refcnt--; return r; }
    memset(b->data, 0, KFS_BS);
    if (type != KFS_BT_ITABLE && type != KFS_BT_RAW) {
        struct kfs_bhdr *h = (struct kfs_bhdr *)b->data;
        h->magic = kfs_btype_magic(type);
        h->blocknr = blk;
        h->owner = owner;
    }
    b->flags |= KFS_B_VALID | KFS_B_VERIFIED;
    b->type = (uint16_t)type;
    b->islot_ok = 0xFFFF;
    *out = b;
    return 0;
}

void kfs_brelse(struct kfs_fs *fs, struct kfs_buf *b) {
    (void)fs;
    if (!b) return;
    KFS_ASSERT(b->refcnt > 0);
    b->refcnt--;
}

/* A metadata block was freed: its cached contents (and any pending journal or checkpoint
 * write of it) must disappear so nothing stale is ever written over the block's next user.
 * The buffer itself stays (invalid) because the current handle may need to undo this. */
int kfs_bforget(struct kfs_fs *fs, uint64_t blk) {
    struct kfs_buf *b = kfs_bpeek(fs, blk);
    if (!b) return 0;
    if (fs->j.in_handle) {
        int r = kfs_tx_dirty(fs, b);     /* saves undo state; makes it DIRTY (undone below) */
        if (r < 0) return r;
    }
    if (b->flags & KFS_B_DIRTY) {
        kfs_list_del(&b->txn);
        fs->j.txn_nbufs--;
    }
    if (b->flags & KFS_B_CKPT) {
        kfs_list_del(&b->ckpt);
        fs->j.nckpt--;
    }
    b->flags &= ~(KFS_B_VALID | KFS_B_VERIFIED | KFS_B_DIRTY | KFS_B_CKPT | KFS_B_REPLAY);
    b->type = 0;
    b->islot_ok = b->islot_mod = 0;
    return 0;
}

/* Read-only mount: install a replayed journal image as the block's contents. */
struct kfs_buf *kfs_cache_insert_replay(struct kfs_fs *fs, uint64_t blk, const void *data) {
    struct kfs_buf *b = buf_get(fs, blk);
    if (!b) return 0;
    memcpy(b->data, data, KFS_BS);
    b->flags = KFS_B_VALID | KFS_B_REPLAY;
    b->type = 0;
    b->islot_ok = b->islot_mod = 0;
    return b;
}
