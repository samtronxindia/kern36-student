/* K36FS - consistency checker (the engine behind fsck.k36fs).
 *
 * Read-only. The volume is mounted with KFS_MOUNT_RDONLY, so a dirty journal is replayed into
 * memory only, and every metadata block is checksum-verified as it is read. On top of that:
 *
 *   1. both superblocks are verified and compared;
 *   2. every inode slot of every AG is read: allocated slots must verify and be marked in the
 *      inode bitmap, free slots must not be;
 *   3. every extent tree is walked (order, ranges, depth, key bounds) and every block it
 *      references is recorded in a "seen" bitmap: a block seen twice is doubly used;
 *   4. directories are traversed breadth-first from the root (explicit queue, no recursion):
 *      header/index/leaf structure, name hashes, entry types, ".." pointers, reachability,
 *      and link counts are computed;
 *   5. the block bitmaps are compared with the seen bitmap (leaked or doubly-used blocks),
 *      and AG free counts with both bitmaps;
 *   6. the orphan list is walked; unreachable inodes are only acceptable on it.
 */
#include "kfs_internal.h"

struct ck {
    struct kfs_fs *fs;
    void (*report)(void *ctx, const char *msg);
    void *ctx;
    unsigned flags;
    uint32_t problems;
    uint8_t *seen;        /* block -> referenced */
    uint32_t *refs;       /* inode -> directory entries naming it */
    uint8_t *alloc;       /* inode -> allocated (valid inode with mode != 0) */
    uint8_t *reached;     /* directory inode -> visited by the traversal */
    uint8_t *orphan;      /* inode -> on the orphan list */
    uint32_t *subdirs;    /* directory -> number of subdirectories */
    /* per-inode walk state */
    kfs_ino_t cur;
    uint64_t nblocks, max_lblk_end;
    int cur_meta;
    char line[200];
};

static void say(struct ck *c, int problem, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    kfs_vsnprintf(c->line, sizeof c->line, fmt, ap);
    va_end(ap);
    if (problem) c->problems++;
    if ((problem || (c->flags & KFS_FSCK_VERBOSE)) && c->report) c->report(c->ctx, c->line);
}

static void mark(struct ck *c, uint64_t blk, const char *what) {
    if (blk >= c->fs->block_count) {
        say(c, 1, "inode %llu: %s block %llu is outside the volume", (unsigned long long)c->cur, what,
            (unsigned long long)blk);
        return;
    }
    uint8_t *byte = &c->seen[blk >> 3];
    uint8_t bit = (uint8_t)(1u << (blk & 7));
    if (*byte & bit)
        say(c, 1, "block %llu is used twice (second use: inode %llu %s)", (unsigned long long)blk,
            (unsigned long long)c->cur, what);
    *byte |= bit;
}

static int leaf_cb(void *ctx, uint64_t lblk, uint64_t pblk, uint32_t len) {
    struct ck *c = ctx;
    for (uint32_t i = 0; i < len; i++) mark(c, pblk + i, c->cur_meta ? "metadata" : "data");
    c->nblocks += len;
    if (lblk + len > c->max_lblk_end) c->max_lblk_end = lblk + len;
    return 0;
}

static int node_cb(void *ctx, uint64_t blk, uint32_t depth) {
    struct ck *c = ctx;
    (void)depth;
    mark(c, blk, "extent node");
    c->nblocks++;
    return 0;
}

static const char *estr(int e) { return kfs_strerror(e); }

/* ---------------------------------------------------------------- directories */

static int queue_push(kfs_ino_t **q, uint64_t *n, uint64_t *cap, kfs_ino_t v) {
    if (*n == *cap) {
        uint64_t nc = *cap ? *cap * 2 : 256;
        kfs_ino_t *nq = kfs_malloc(sizeof(kfs_ino_t) * nc);
        if (!nq) return KFS_ENOMEM;
        if (*n) memcpy(nq, *q, sizeof(kfs_ino_t) * *n);
        kfs_free(*q);
        *q = nq;
        *cap = nc;
    }
    (*q)[(*n)++] = v;
    return 0;
}

/* Check one directory's structure and entries; enqueue subdirectories. */
static int check_dir(struct ck *c, struct kfs_iref *d, kfs_ino_t **q, uint64_t *qn, uint64_t *qcap) {
    struct kfs_fs *fs = c->fs;
    kfs_ino_t dino = d->ino;
    uint64_t p;
    struct kfs_buf *hb = 0;
    int e;
    if ((e = kfs_dir_map(fs, d, 0, &p)) < 0 || (e = kfs_bread(fs, p, KFS_BT_DIRHDR, dino, &hb)) < 0) {
        say(c, 1, "directory %llu: header unreadable (%s)", (unsigned long long)dino, estr(e));
        return 0;
    }
    const struct kfs_ddirhdr *h = (const struct kfs_ddirhdr *)hb->data;
    uint32_t gd = h->global_depth, nl = h->nleaves;
    uint64_t nent = h->nentries, counted = 0;
    if (gd > KFS_DIR_MAX_DEPTH || nl == 0 || nl > KFS_DIR_MAX_LEAVES || nl > (1u << gd)) {
        say(c, 1, "directory %llu: bad header (depth %u, %u leaves)", (unsigned long long)dino, gd, nl);
        kfs_brelse(fs, hb);
        return 0;
    }
    if (d->di->size != (uint64_t)(nl + 1) * KFS_BS)
        say(c, 1, "directory %llu: size %llu, expected %llu", (unsigned long long)dino,
            (unsigned long long)d->di->size, (unsigned long long)(nl + 1) * KFS_BS);
    /* Every slot -> a leaf whose (depth, prefix) covers the slot; each leaf covered by
     * exactly 2^(gd - ld) slots. */
    uint32_t *cover = kfs_zalloc(sizeof(uint32_t) * (nl + 1));
    if (!cover) { kfs_brelse(fs, hb); return KFS_ENOMEM; }
    uint32_t nslots = 1u << gd;
    for (uint32_t s = 0; s < nslots; s++) {
        uint32_t leaf;
        if ((e = kfs_dir_index_get(fs, d, hb, s, &leaf)) < 0) {
            say(c, 1, "directory %llu: index slot %u bad (%s)", (unsigned long long)dino, s, estr(e));
            break;
        }
        cover[leaf]++;
    }
    for (uint32_t lf = 1; lf <= nl && e == 0; lf++) {
        struct kfs_buf *lb;
        if ((e = kfs_dir_map(fs, d, lf, &p)) < 0 || (e = kfs_bread(fs, p, KFS_BT_DIRLEAF, dino, &lb)) < 0) {
            say(c, 1, "directory %llu: leaf %u unreadable (%s)", (unsigned long long)dino, lf, estr(e));
            e = 0;
            continue;
        }
        const struct kfs_ddirleaf *l = (const struct kfs_ddirleaf *)lb->data;
        if (l->local_depth > gd || cover[lf] != (1u << (gd - l->local_depth)) ||
            l->used > KFS_DIRLEAF_SPACE)
            say(c, 1, "directory %llu: leaf %u depth %u covered by %u slots", (unsigned long long)dino, lf,
                l->local_depth, cover[lf]);
        else {
            /* The slots naming this leaf must be exactly those with its prefix. */
            uint32_t span = 1u << (gd - l->local_depth), s0 = l->prefix * span, leaf = 0;
            if (s0 + span > nslots || kfs_dir_index_get(fs, d, hb, s0, &leaf) < 0 || leaf != lf)
                say(c, 1, "directory %llu: leaf %u prefix %u not where the index puts it",
                    (unsigned long long)dino, lf, l->prefix);
        }
        uint32_t off = 0, n = 0;
        while (off < l->used) {
            const struct kfs_ddirent *de = (const struct kfs_ddirent *)(lb->data + 0x30 + off);
            if (l->used - off < 20 || de->rec_len != KFS_DIRENT_RECLEN(de->name_len) ||
                de->rec_len > l->used - off || de->name_len == 0) {
                say(c, 1, "directory %llu: leaf %u entry at %u malformed", (unsigned long long)dino, lf, off);
                break;
            }
            char nm[KFS_NAME_MAX + 1];
            memcpy(nm, de->name, de->name_len);
            nm[de->name_len] = 0;
            int badname = 0;
            for (uint32_t i = 0; i < de->name_len; i++) if (de->name[i] == '/' || de->name[i] == 0) badname = 1;
            if ((de->name_len == 1 && de->name[0] == '.') ||
                (de->name_len == 2 && de->name[0] == '.' && de->name[1] == '.')) badname = 1;
            if (badname)
                say(c, 1, "directory %llu: invalid name '%s'", (unsigned long long)dino, nm);
            if (de->hash != kfs_name_hash(fs->hash_seed, de->name, de->name_len))
                say(c, 1, "directory %llu: entry '%s' has a wrong hash", (unsigned long long)dino,
                    nm);
            else if (l->local_depth && (uint32_t)(de->hash >> (KFS_HASH_BITS - l->local_depth)) != l->prefix)
                say(c, 1, "directory %llu: entry '%s' in the wrong leaf", (unsigned long long)dino,
                    nm);
            kfs_ino_t t = de->ino;
            if (t == 0 || t >= fs->inode_count || !(c->alloc[t >> 3] & (1u << (t & 7)))) {
                say(c, 1, "directory %llu: '%s' points to unallocated inode %llu", (unsigned long long)dino,
                    nm, (unsigned long long)t);
            } else {
                struct kfs_iref ti;
                if (kfs_iget(fs, t, &ti) == 0) {
                    if (kfs_mode_ftype(ti.di->mode) != de->ftype)
                        say(c, 1, "directory %llu: '%s' type %u does not match inode %llu",
                            (unsigned long long)dino, nm, de->ftype,
                            (unsigned long long)t);
                    if ((ti.di->mode & KFS_S_IFMT) == KFS_S_IFDIR) {
                        c->subdirs[dino]++;
                        if (ti.di->parent != dino)
                            say(c, 1, "directory %llu: '..' of %llu is %llu, expected %llu", (unsigned long long)dino,
                                (unsigned long long)t, (unsigned long long)ti.di->parent, (unsigned long long)dino);
                        if (c->reached[t >> 3] & (1u << (t & 7)))
                            say(c, 1, "directory %llu is linked more than once", (unsigned long long)t);
                        else {
                            c->reached[t >> 3] |= (uint8_t)(1u << (t & 7));
                            if ((e = queue_push(q, qn, qcap, t)) < 0) { kfs_iput(fs, &ti); kfs_brelse(fs, lb); goto out; }
                        }
                    }
                    kfs_iput(fs, &ti);
                }
                c->refs[t]++;
            }
            off += de->rec_len;
            n++;
        }
        if (n != l->count)
            say(c, 1, "directory %llu: leaf %u count %u but %u entries", (unsigned long long)dino, lf, l->count, n);
        counted += n;
        kfs_brelse(fs, lb);
    }
    if (counted != nent)
        say(c, 1, "directory %llu: header says %llu entries, found %llu", (unsigned long long)dino,
            (unsigned long long)nent, (unsigned long long)counted);
    e = 0;
out:
    kfs_free(cover);
    kfs_brelse(fs, hb);
    return e;
}

/* Which logical blocks may a directory map? 0..nleaves and its index blocks. */
struct dirmap_ck { struct ck *c; uint32_t nleaves, nidx; kfs_ino_t ino; };
static int dirmap_cb(void *ctx, uint64_t lblk, uint64_t pblk, uint32_t len) {
    struct dirmap_ck *m = ctx;
    for (uint64_t l = lblk; l < lblk + len; l++) {
        int ok = l <= m->nleaves || (l >= KFS_DIR_INDEX_BASE && l < KFS_DIR_INDEX_BASE + m->nidx);
        if (!ok) {
            say(m->c, 1, "directory %llu maps stray logical block %llu", (unsigned long long)m->ino,
                (unsigned long long)l);
            break;
        }
    }
    (void)pblk;
    return 0;
}

/* ---------------------------------------------------------------- main */

int kfs_fsck(struct kfs_blockdev *dev, unsigned flags, void (*report)(void *ctx, const char *msg), void *ctx) {
    struct ck c;
    memset(&c, 0, sizeof c);
    c.report = report;
    c.ctx = ctx;
    c.flags = flags;
    int e;

    /* 1. superblocks, checked raw before mounting */
    uint8_t *raw = kfs_malloc(2 * KFS_BS);
    if (!raw) return KFS_ENOMEM;
    if (dev->read(dev->ctx, 0, 1, raw) < 0 || dev->read(dev->ctx, dev->block_count - 1, 1, raw + KFS_BS) < 0) {
        kfs_free(raw);
        return KFS_EIO;
    }
    const struct kfs_dsuper *s0 = (const struct kfs_dsuper *)raw, *s1 = (const struct kfs_dsuper *)(raw + KFS_BS);
    uint32_t seed0 = kfs_crc32c(~0u, s0->uuid, 16), seed1 = kfs_crc32c(~0u, s1->uuid, 16);
    int p_ok = s0->h.magic == KFS_MAGIC_SUPER && s0->h.blocknr == 0 && s0->h.csum == kfs_block_csum(seed0, raw);
    int b_ok = s1->h.magic == KFS_MAGIC_SUPER && s1->h.blocknr == dev->block_count - 1 &&
               s1->h.csum == kfs_block_csum(seed1, raw + KFS_BS);
    /* (a bad primary is judged after the journal replay below: a crash during a checkpoint
     * can tear it, and replay rewrites it from the journal) */
    if (!b_ok) say(&c, 1, "backup superblock (block %llu) is corrupt or missing",
                   (unsigned long long)(dev->block_count - 1));
    if (p_ok && b_ok && (memcmp(s0->uuid, s1->uuid, 16) || s0->block_count != s1->block_count ||
                         s0->ag_count != s1->ag_count || s0->inode_count != s1->inode_count ||
                         s0->journal_blocks != s1->journal_blocks))
        say(&c, 1, "backup superblock does not match the primary");
    int jsb_bad = 0, home_clean = p_ok && s0->state == KFS_SB_STATE_CLEAN;
    /* Both journal superblock copies should be valid on a volume that has been unmounted or
     * recovered (a torn copy is tolerated by mount and rewritten by the next checkpoint). */
    if (p_ok) {
        uint64_t jstart = s0->journal_start;
        for (uint32_t k = 0; k < KFS_JSB_COPIES; k++) {
            uint64_t jb = jstart + k;
            const struct kfs_djsuper *js = (const struct kfs_djsuper *)raw;
            if (dev->read(dev->ctx, jb, 1, raw) < 0) break;
            if (js->h.magic != KFS_MAGIC_JSUPER || js->h.blocknr != jb || js->h.csum != kfs_block_csum(seed0, raw) ||
                (js->generation & 1) != k)
                jsb_bad |= 1 << k;
        }
    }
    kfs_free(raw);

    struct kfs_fs *fs;
    if ((e = kfs_mount(dev, KFS_MOUNT_RDONLY, &fs)) < 0) {
        say(&c, 1, "cannot mount read-only: %s", estr(e));
        return (int)c.problems;
    }
    c.fs = fs;
    /* Judge the superblock as it will be once the journal is replayed: on a volume that was
     * not unmounted, the home copy of block 0 (state, free counts) may lag the journal. */
    int was_clean = 0;
    {
        struct kfs_buf *sb;
        if (kfs_sb_get(fs, &sb) == 0) {
            was_clean = ((const struct kfs_dsuper *)sb->data)->state == KFS_SB_STATE_CLEAN && fs->j.replayed_txns == 0;
            kfs_brelse(fs, sb);
        }
    }
    if (!p_ok) {
        if (fs->j.replayed_sb) say(&c, 0, "primary superblock torn, the journal holds its replacement");
        else say(&c, 1, "primary superblock is corrupt");
    }
    /* A torn journal superblock copy is an expected outcome of a crash during a checkpoint
     * (mount uses the other copy, the next checkpoint rewrites it), so it is only reported as a
     * problem when the home superblock says CLEAN. Known false positive: a power cut exactly
     * during the last journal-superblock write of kfs_unmount (home superblock already CLEAN)
     * looks identical to media damage; the next read-write mount repairs it either way. */
    for (uint32_t k = 0; k < KFS_JSB_COPIES; k++)
        if (jsb_bad & (1 << k))
            say(&c, home_clean || jsb_bad == 3, "journal superblock copy %u (block %llu) is corrupt%s", k,
                (unsigned long long)(fs->journal_start + k), home_clean ? "" : " (torn by a crash; rewritten at next mount)");
    say(&c, 0, "volume: %llu blocks, %u AGs of %u blocks, %llu inodes, journal %u blocks",
        (unsigned long long)fs->block_count, fs->ag_count, fs->ag_blocks,
        (unsigned long long)fs->inode_count, fs->journal_blocks);
    if (fs->j.replayed_txns)
        say(&c, 0, "journal: %llu committed transaction(s) not yet checkpointed (replayed in memory)",
            (unsigned long long)fs->j.replayed_txns);
    else
        say(&c, 0, "journal: empty");
    if (!was_clean) say(&c, 0, "not cleanly unmounted: lazily updated superblock counters not checked");

    uint64_t ni = fs->inode_count;
    c.seen = kfs_zalloc((size_t)(fs->block_count + 7) / 8);
    c.refs = kfs_zalloc(sizeof(uint32_t) * (size_t)ni);
    c.subdirs = kfs_zalloc(sizeof(uint32_t) * (size_t)ni);
    c.alloc = kfs_zalloc((size_t)(ni + 7) / 8);
    c.reached = kfs_zalloc((size_t)(ni + 7) / 8);
    c.orphan = kfs_zalloc((size_t)(ni + 7) / 8);
    kfs_ino_t *q = 0;
    uint64_t qn = 0, qcap = 0, qi = 0;
    if (!c.seen || !c.refs || !c.subdirs || !c.alloc || !c.reached || !c.orphan) { e = KFS_ENOMEM; goto out; }

    /* fixed metadata */
    c.cur = 0;
    mark(&c, 0, "superblock");
    for (uint64_t b = fs->journal_start; b < fs->journal_start + fs->journal_blocks; b++) mark(&c, b, "journal");
    mark(&c, fs->backup_sb, "backup superblock");

    /* 2. AGs and inodes */
    for (uint32_t ag = 0; ag < fs->ag_count; ag++) {
        uint64_t base = kfs_ag_base(fs, ag);
        uint32_t meta = KFS_AG_META_BLOCKS + fs->itable_blocks;
        for (uint32_t i = 0; i < meta; i++) mark(&c, base + i, "AG metadata");
        struct kfs_buf *hb, *ib;
        if ((e = kfs_bread(fs, base, KFS_BT_AGHDR, ag, &hb)) < 0) { say(&c, 1, "AG %u header: %s", ag, estr(e)); continue; }
        if ((e = kfs_bread(fs, base + 2, KFS_BT_IBITMAP, ag, &ib)) < 0) {
            say(&c, 1, "AG %u inode bitmap: %s", ag, estr(e));
            kfs_brelse(fs, hb);
            continue;
        }
        const struct kfs_dag *d = (const struct kfs_dag *)hb->data;
        uint32_t used_i = 0, dirs = 0;
        for (uint32_t k = 0; k < fs->ipg; k++) {
            kfs_ino_t ino = (uint64_t)ag * fs->ipg + k;
            int inb = kfs_bit_test(ib->data + 32, k);
            used_i += (uint32_t)inb;
            if (ino == 0) { if (!inb) say(&c, 1, "inode 0 is not reserved in the bitmap"); continue; }
            struct kfs_iref ir;
            e = kfs_iget(fs, ino, &ir);
            if (e == KFS_ENOENT) {
                if (inb) say(&c, 1, "inode %llu is marked in use but is free", (unsigned long long)ino);
                continue;
            }
            if (e < 0) { say(&c, 1, "inode %llu: %s", (unsigned long long)ino, estr(e)); continue; }
            if (!inb) say(&c, 1, "inode %llu is in use but marked free", (unsigned long long)ino);
            c.alloc[ino >> 3] |= (uint8_t)(1u << (ino & 7));
            uint32_t t = ir.di->mode & KFS_S_IFMT;
            if (t == KFS_S_IFDIR) dirs++;
            c.cur = ino;
            c.nblocks = 0;
            c.max_lblk_end = 0;
            c.cur_meta = t != KFS_S_IFREG;
            if ((e = kfs_xwalk(fs, &ir, leaf_cb, node_cb, &c)) < 0)
                say(&c, 1, "inode %llu: extent tree: %s", (unsigned long long)ino, estr(e));
            if (c.nblocks != ir.di->blocks)
                say(&c, 1, "inode %llu: block count %llu, found %llu", (unsigned long long)ino,
                    (unsigned long long)ir.di->blocks, (unsigned long long)c.nblocks);
            if (t == KFS_S_IFREG && c.max_lblk_end * KFS_BS > ((ir.di->size + KFS_BS - 1) & ~(uint64_t)(KFS_BS - 1)) &&
                !(ir.di->iflags & KFS_IFL_ORPHAN))
                say(&c, 1, "inode %llu: blocks mapped beyond end of file (size %llu)", (unsigned long long)ino,
                    (unsigned long long)ir.di->size);
            if (t == KFS_S_IFLNK) {
                if (ir.di->size == 0 || ir.di->size > KFS_SYMLINK_MAX ||
                    (!(ir.di->iflags & KFS_IFL_INLINE) && (ir.di->size <= KFS_INLINE_MAX || c.nblocks != 1)))
                    say(&c, 1, "symlink %llu: bad size/layout", (unsigned long long)ino);
                else if (!(ir.di->iflags & KFS_IFL_INLINE)) {
                    uint64_t p;
                    struct kfs_buf *sb;
                    if ((e = kfs_dir_map(fs, &ir, 0, &p)) < 0 || (e = kfs_bread(fs, p, KFS_BT_SYMLINK, ino, &sb)) < 0)
                        say(&c, 1, "symlink %llu: target block: %s", (unsigned long long)ino, estr(e));
                    else kfs_brelse(fs, sb);
                }
            }
            if (t == KFS_S_IFDIR && e == 0) {
                struct kfs_buf *dh;
                uint64_t p;
                if (kfs_dir_map(fs, &ir, 0, &p) == 0 && kfs_bread(fs, p, KFS_BT_DIRHDR, ino, &dh) == 0) {
                    const struct kfs_ddirhdr *h = (const struct kfs_ddirhdr *)dh->data;
                    struct dirmap_ck m = { &c, h->nleaves,
                        h->global_depth > KFS_DIR_INLINE_DEPTH ?
                            ((1u << h->global_depth) + KFS_DIR_IDX_PER_BLOCK - 1) / KFS_DIR_IDX_PER_BLOCK : 0, ino };
                    kfs_brelse(fs, dh);
                    kfs_xwalk(fs, &ir, dirmap_cb, 0, &m);
                }
            }
            kfs_iput(fs, &ir);
        }
        if (used_i != fs->ipg - d->free_inodes)
            say(&c, 1, "AG %u: inode bitmap has %u used, header says %u free of %u", ag, used_i,
                d->free_inodes, fs->ipg);
        if (dirs != d->used_dirs)
            say(&c, 1, "AG %u: %u directories, header says %u", ag, dirs, d->used_dirs);
        kfs_brelse(fs, ib);
        kfs_brelse(fs, hb);
    }

    /* 3. directory tree from the root */
    if (!(c.alloc[KFS_ROOT_INO >> 3] & (1u << KFS_ROOT_INO))) {
        say(&c, 1, "root directory missing");
    } else {
        c.reached[KFS_ROOT_INO >> 3] |= (uint8_t)(1u << KFS_ROOT_INO);
        if ((e = queue_push(&q, &qn, &qcap, KFS_ROOT_INO)) < 0) goto out;
        for (qi = 0; qi < qn; qi++) {
            struct kfs_iref d;
            if ((e = kfs_iget(fs, q[qi], &d)) < 0) { say(&c, 1, "directory %llu: %s", (unsigned long long)q[qi], estr(e)); continue; }
            if ((d.di->mode & KFS_S_IFMT) == KFS_S_IFDIR) e = check_dir(&c, &d, &q, &qn, &qcap);
            kfs_iput(fs, &d);
            if (e < 0) goto out;
        }
        struct kfs_iref r;
        if (kfs_iget(fs, KFS_ROOT_INO, &r) == 0) {
            if (r.di->parent != KFS_ROOT_INO) say(&c, 1, "root '..' is not the root");
            kfs_iput(fs, &r);
        }
    }

    /* 4. orphan list */
    {
        struct kfs_buf *sb;
        if ((e = kfs_sb_get(fs, &sb)) == 0) {
            kfs_ino_t o = ((const struct kfs_dsuper *)sb->data)->orphan_head;
            kfs_brelse(fs, sb);
            uint64_t n = 0;
            while (o) {
                if (o >= ni || !(c.alloc[o >> 3] & (1u << (o & 7)))) { say(&c, 1, "orphan list names free inode %llu", (unsigned long long)o); break; }
                if (c.orphan[o >> 3] & (1u << (o & 7))) { say(&c, 1, "orphan list has a cycle"); break; }
                c.orphan[o >> 3] |= (uint8_t)(1u << (o & 7));
                struct kfs_iref ir;
                if (kfs_iget(fs, o, &ir) < 0) break;
                if (!(ir.di->iflags & KFS_IFL_ORPHAN)) say(&c, 1, "inode %llu on the orphan list lacks the flag", (unsigned long long)o);
                o = ir.di->orphan_next;
                kfs_iput(fs, &ir);
                n++;
            }
            if (n) say(&c, 0, "orphan list: %llu inode(s) awaiting cleanup at next read-write mount",
                       (unsigned long long)n);
        }
    }

    /* 5. link counts and reachability */
    for (kfs_ino_t ino = 1; ino < ni; ino++) {
        if (!(c.alloc[ino >> 3] & (1u << (ino & 7)))) continue;
        struct kfs_iref ir;
        if (kfs_iget(fs, ino, &ir) < 0) continue;
        int isdir = (ir.di->mode & KFS_S_IFMT) == KFS_S_IFDIR;
        int orph = (c.orphan[ino >> 3] >> (ino & 7)) & 1;
        if ((ir.di->iflags & KFS_IFL_ORPHAN) && !orph)
            say(&c, 1, "inode %llu is flagged orphan but not on the list", (unsigned long long)ino);
        uint64_t expect = isdir ? (c.refs[ino] || ino == KFS_ROOT_INO ? 2u + c.subdirs[ino] : 0) : c.refs[ino];
        if (c.refs[ino] == 0 && ino != KFS_ROOT_INO) {
            if (!orph) say(&c, 1, "inode %llu is allocated but not in any directory", (unsigned long long)ino);
            else if (ir.di->nlink != 0) say(&c, 1, "unreferenced orphan %llu has %u links", (unsigned long long)ino, ir.di->nlink);
        } else if (ir.di->nlink != expect) {
            say(&c, 1, "inode %llu: link count %u, expected %llu", (unsigned long long)ino, ir.di->nlink,
                (unsigned long long)expect);
        }
        kfs_iput(fs, &ir);
    }

    /* 6. block bitmaps against what is actually referenced */
    {
        uint64_t total_free = 0;
        for (uint32_t ag = 0; ag < fs->ag_count; ag++) {
            uint64_t base = kfs_ag_base(fs, ag);
            uint32_t size = kfs_ag_size(fs, ag), nfree = 0, leaked = 0, unmarked = 0;
            struct kfs_buf *hb, *bb;
            if (kfs_bread(fs, base, KFS_BT_AGHDR, ag, &hb) < 0) continue;
            if ((e = kfs_bread(fs, base + 1, KFS_BT_BBITMAP, ag, &bb)) < 0) {
                say(&c, 1, "AG %u block bitmap: %s", ag, estr(e));
                kfs_brelse(fs, hb);
                continue;
            }
            for (uint32_t i = 0; i < KFS_BITMAP_BITS; i++) {
                int used = kfs_bit_test(bb->data + 32, i);
                if (i >= size) { if (!used) unmarked++; continue; }
                uint64_t blk = base + i;
                int s = (c.seen[blk >> 3] >> (blk & 7)) & 1;
                if (!used) nfree++;
                if (used && !s) {
                    if (leaked++ < 5) say(&c, 1, "block %llu is marked used but nothing references it", (unsigned long long)blk);
                } else if (!used && s) {
                    if (unmarked++ < 5) say(&c, 1, "block %llu is in use but marked free", (unsigned long long)blk);
                }
            }
            if (leaked > 5) say(&c, 1, "AG %u: %u leaked blocks in total", ag, leaked);
            if (unmarked > 5) say(&c, 1, "AG %u: %u used-but-free blocks in total", ag, unmarked);
            const struct kfs_dag *d = (const struct kfs_dag *)hb->data;
            if (d->free_blocks != nfree)
                say(&c, 1, "AG %u: header says %u free blocks, bitmap has %u", ag, d->free_blocks, nfree);
            total_free += nfree;
            kfs_brelse(fs, bb);
            kfs_brelse(fs, hb);
        }
        struct kfs_buf *sb;
        if (was_clean && kfs_sb_get(fs, &sb) == 0) {
            const struct kfs_dsuper *s = (const struct kfs_dsuper *)sb->data;
            if (s->free_blocks != total_free)
                say(&c, 1, "superblock free block count %llu, actual %llu", (unsigned long long)s->free_blocks,
                    (unsigned long long)total_free);
            kfs_brelse(fs, sb);
        }
        say(&c, 0, "%llu free blocks, %llu directories reached", (unsigned long long)total_free,
            (unsigned long long)qn);
    }
    e = 0;
out:
    kfs_free(q);
    kfs_free(c.seen);
    kfs_free(c.refs);
    kfs_free(c.subdirs);
    kfs_free(c.alloc);
    kfs_free(c.reached);
    kfs_free(c.orphan);
    kfs_unmount(fs);
    if (e < 0) return e;
    return (int)c.problems;
}
