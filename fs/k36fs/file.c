/* K36FS - file data: read, write, truncate, and freeing inodes (orphan list).
 *
 * Ordered data mode. File contents never pass through the journal:
 *   - a write into a hole allocates blocks inside a handle and writes the data to them
 *     immediately (unflushed). The commit flushes before writing its commit record, so the
 *     data is durable before the metadata that points to it. A newly allocated block that is
 *     only partly written is zero-filled first: no stale disk contents can become visible.
 *   - a write over already-mapped blocks goes straight to them; like ext4 data=ordered,
 *     such an overwrite is not atomic across a crash (each block is old or new).
 *   - growing a file zeroes the slack after the old end of file in its last block, which
 *     may hold bytes from before a truncate or from an uncommitted write.
 *
 * Long operations (big writes, truncates, deleting a file) run as several handles so no
 * transaction outgrows the journal. Truncate and delete put the inode on the orphan list
 * (head in the superblock, linked through the inodes) in their first handle and take it off
 * in their last; mount finishes whatever a crash interrupted.
 */
#include "kfs_internal.h"

#define TRIM_BUDGET 48u

int kfs_sb_get(struct kfs_fs *fs, struct kfs_buf **out) {
    return kfs_bread(fs, 0, KFS_BT_SUPER, 0, out);
}

int kfs_orphan_add(struct kfs_fs *fs, struct kfs_iref *ir) {
    if (ir->di->iflags & KFS_IFL_ORPHAN) return 0;
    struct kfs_buf *sb;
    int e = kfs_sb_get(fs, &sb);
    if (e < 0) return e;
    if ((e = kfs_tx_dirty(fs, sb)) == 0 && (e = kfs_idirty(fs, ir)) == 0) {
        struct kfs_dsuper *s = (struct kfs_dsuper *)sb->data;
        ir->di->orphan_next = s->orphan_head;
        ir->di->iflags |= KFS_IFL_ORPHAN;
        s->orphan_head = ir->ino;
    }
    kfs_brelse(fs, sb);
    return e;
}

int kfs_orphan_remove(struct kfs_fs *fs, struct kfs_iref *ir) {
    if (!(ir->di->iflags & KFS_IFL_ORPHAN)) return 0;
    struct kfs_buf *sb;
    int e = kfs_sb_get(fs, &sb);
    if (e < 0) return e;
    struct kfs_dsuper *s = (struct kfs_dsuper *)sb->data;
    if (s->orphan_head == ir->ino) {
        if ((e = kfs_tx_dirty(fs, sb)) == 0) s->orphan_head = ir->di->orphan_next;
    } else {
        kfs_ino_t cur = s->orphan_head;
        e = KFS_ECORRUPT;
        for (uint64_t guard = 0; cur && guard < fs->inode_count; guard++) {
            struct kfs_iref p;
            int r = kfs_iget(fs, cur, &p);
            if (r < 0) { e = r == KFS_ENOENT ? KFS_ECORRUPT : r; break; }
            if (p.di->orphan_next == ir->ino) {
                if ((e = kfs_idirty(fs, &p)) == 0) p.di->orphan_next = ir->di->orphan_next;
                kfs_iput(fs, &p);
                break;
            }
            cur = p.di->orphan_next;
            kfs_iput(fs, &p);
        }
    }
    kfs_brelse(fs, sb);
    if (e < 0) return e;
    if ((e = kfs_idirty(fs, ir)) < 0) return e;
    ir->di->orphan_next = 0;
    ir->di->iflags &= (uint16_t)~KFS_IFL_ORPHAN;
    return 0;
}

/* Remove mappings at and beyond `from`, a handle at a time; then either drop the inode from
 * the orphan list or (free_inode) release the inode itself. Each handle leaves a consistent
 * file whose blocks beyond i_size may still be mapped, which is fine. */
static int trim_finish(struct kfs_fs *fs, kfs_ino_t ino, uint64_t from, int free_inode) {
    for (;;) {
        int e = kfs_tx_begin(fs, KFS_CREDITS_DATA);
        if (e < 0) return e;
        struct kfs_iref ir;
        int more = 0;
        if ((e = kfs_iget(fs, ino, &ir)) < 0) return kfs_tx_end(fs, e);
        e = kfs_xtrim(fs, &ir, from, TRIM_BUDGET, &more);
        if (e == 0 && !more) {
            e = kfs_orphan_remove(fs, &ir);
            if (e == 0 && free_inode) {
                int is_dir = (ir.di->mode & KFS_S_IFMT) == KFS_S_IFDIR;
                if ((e = kfs_ifree(fs, ino, is_dir)) == 0 && (e = kfs_idirty(fs, &ir)) == 0) {
                    uint32_t gen = ir.di->generation;
                    memset(ir.di, 0, KFS_INODE_SIZE);
                    ir.di->ino = ino;
                    ir.di->generation = gen;   /* mode 0 = free; generation survives */
                }
            }
        }
        kfs_iput(fs, &ir);
        if ((e = kfs_tx_end(fs, e)) < 0) return e;
        if (!more) return 0;
    }
}

int kfs_evict(struct kfs_fs *fs, kfs_ino_t ino) { return trim_finish(fs, ino, 0, 1); }

int kfs_process_orphans(struct kfs_fs *fs) {
    uint32_t n = 0;
    for (uint64_t guard = 0; guard <= fs->inode_count; guard++) {
        struct kfs_buf *sb;
        int e = kfs_sb_get(fs, &sb);
        if (e < 0) return e;
        kfs_ino_t ino = ((struct kfs_dsuper *)sb->data)->orphan_head;
        kfs_brelse(fs, sb);
        if (!ino) {
            if (n) kfs_log("k36fs: finished %u interrupted truncate/delete(s)\n", (unsigned)n);
            return 0;
        }
        struct kfs_iref ir;
        if ((e = kfs_iget(fs, ino, &ir)) < 0) return e == KFS_ENOENT ? KFS_ECORRUPT : e;
        if (!(ir.di->iflags & KFS_IFL_ORPHAN)) { kfs_iput(fs, &ir); return KFS_ECORRUPT; }
        int dead = ir.di->nlink == 0;
        uint64_t from = (ir.di->size + KFS_BS - 1) / KFS_BS;
        kfs_iput(fs, &ir);
        if ((e = trim_finish(fs, ino, dead ? 0 : from, dead)) < 0) return e;
        n++;
    }
    return KFS_ECORRUPT;   /* cycle in the orphan list */
}

/* Zero the bytes after the current end of file inside its last block (before growing). */
int kfs_zero_tail(struct kfs_fs *fs, struct kfs_iref *ir, uint64_t new_size) {
    uint64_t size = ir->di->size;
    uint32_t off = (uint32_t)(size % KFS_BS);
    if (off == 0 || new_size <= size) return 0;
    uint64_t pblk, run;
    int e = kfs_xmap(fs, ir, size / KFS_BS, &pblk, &run);
    if (e < 0 || !pblk) return e;
    if ((e = kfs_dev_read(fs, pblk, 1, fs->bounce)) < 0) return e;
    memset(fs->bounce + off, 0, KFS_BS - off);
    return kfs_dev_write(fs, pblk, 1, fs->bounce);
}

/* Write bytes [boff, boff+n) of the run of nblk blocks at pblk from src. Fresh blocks were
 * just allocated: whatever the write does not cover is zero, never old disk contents. */
static int write_run(struct kfs_fs *fs, uint64_t pblk, uint32_t boff, const uint8_t *src,
                     uint64_t n, int fresh) {
    while (n) {
        if (boff == 0 && n >= KFS_BS) {
            uint64_t k = n / KFS_BS;
            if (k > 1024) k = 1024;
            int e = kfs_dev_write(fs, pblk, (uint32_t)k, src);
            if (e < 0) return e;
            pblk += k; src += k * KFS_BS; n -= k * KFS_BS;
            continue;
        }
        uint32_t c = KFS_BS - boff;
        if (c > n) c = (uint32_t)n;
        int e;
        if (fresh) memset(fs->bounce, 0, KFS_BS);
        else if ((e = kfs_dev_read(fs, pblk, 1, fs->bounce)) < 0) return e;
        memcpy(fs->bounce + boff, src, c);
        if ((e = kfs_dev_write(fs, pblk, 1, fs->bounce)) < 0) return e;
        pblk++; src += c; n -= c; boff = 0;
    }
    return 0;
}

static int check_file(struct kfs_iref *ir) {
    uint32_t t = ir->di->mode & KFS_S_IFMT;
    if (t == KFS_S_IFDIR) return KFS_EISDIR;
    if (t != KFS_S_IFREG) return KFS_EINVAL;
    return 0;
}

int64_t kfs_read(struct kfs_fs *fs, kfs_ino_t ino, uint64_t offset, void *buf, size_t len) {
    struct kfs_iref ir;
    int e = kfs_iget(fs, ino, &ir);
    if (e < 0) return e;
    if ((e = check_file(&ir)) < 0) { kfs_iput(fs, &ir); return e; }
    uint64_t size = ir.di->size;
    if (offset >= size || len == 0) { kfs_iput(fs, &ir); return 0; }
    if (len > size - offset) len = (size_t)(size - offset);
    if (len > ((uint64_t)1 << 62)) len = (size_t)1 << 62;
    uint8_t *dst = buf;
    uint64_t done = 0;
    while (done < len) {
        uint64_t pos = offset + done, pblk, run;
        uint32_t boff = (uint32_t)(pos % KFS_BS);
        if ((e = kfs_xmap(fs, &ir, pos / KFS_BS, &pblk, &run)) < 0) break;
        uint64_t avail = run * KFS_BS - boff;
        uint64_t n = len - done < avail ? len - done : avail;
        if (!pblk) {
            memset(dst + done, 0, n);
        } else if (boff == 0 && n >= KFS_BS) {
            uint64_t k = n / KFS_BS;
            if (k > 1024) k = 1024;
            n = k * KFS_BS;
            if ((e = kfs_dev_read(fs, pblk, (uint32_t)k, dst + done)) < 0) break;
        } else {
            if (n > KFS_BS - boff) n = KFS_BS - boff;
            if ((e = kfs_dev_read(fs, pblk, 1, fs->bounce)) < 0) break;
            memcpy(dst + done, fs->bounce + boff, n);
        }
        done += n;
    }
    kfs_iput(fs, &ir);
    if (e < 0) return done ? (int64_t)done : e;
    return (int64_t)done;
}

int64_t kfs_write(struct kfs_fs *fs, kfs_ino_t ino, uint64_t offset, const void *buf, size_t len) {
    const uint8_t *src = buf;
    uint64_t done = 0;
    int e = 0, first = 1;
    if (fs->error) return fs->error;
    if (fs->rdonly) return KFS_EROFS;
    if (len > ((uint64_t)1 << 62)) len = (size_t)1 << 62;
    if (offset > KFS_MAX_FILE_SIZE || len > KFS_MAX_FILE_SIZE - offset) {
        struct kfs_iref ir;
        if ((e = kfs_iget(fs, ino, &ir)) < 0) return e;
        e = check_file(&ir);
        kfs_iput(fs, &ir);
        return e < 0 ? e : KFS_EFBIG;
    }
    do {
        if ((e = kfs_tx_begin(fs, KFS_CREDITS_DATA)) < 0) break;
        struct kfs_iref ir;
        if ((e = kfs_iget(fs, ino, &ir)) < 0) { kfs_tx_end(fs, e); break; }
        if ((e = check_file(&ir)) < 0) { kfs_iput(fs, &ir); kfs_tx_end(fs, e); break; }
        if (len == 0) { kfs_iput(fs, &ir); kfs_tx_end(fs, 0); break; }
        uint64_t start_done = done;
        if (first && offset + len > ir.di->size) e = kfs_zero_tail(fs, &ir, offset + len);
        first = 0;
        while (e == 0 && done < len && kfs_handle_room(fs) > 24) {
            uint64_t pos = offset + done, pblk, run;
            uint32_t boff = (uint32_t)(pos % KFS_BS);
            uint64_t lblk = pos / KFS_BS;
            uint64_t need = (boff + (len - done) + KFS_BS - 1) / KFS_BS;   /* blocks touched */
            if ((e = kfs_xmap(fs, &ir, lblk, &pblk, &run)) < 0) break;
            uint64_t cnt = need < run ? need : run;
            if (cnt > 1024) cnt = 1024;
            int fresh = 0;
            if (!pblk) {
                uint32_t got;
                if ((e = kfs_alloc_map(fs, &ir, (uint32_t)lblk, (uint32_t)cnt, &pblk, &got)) < 0) break;
                cnt = got;
                fresh = 1;
            }
            uint64_t n = cnt * KFS_BS - boff;
            if (n > len - done) n = len - done;
            if ((e = write_run(fs, pblk, boff, src + done, n, fresh)) < 0) break;
            done += n;
        }
        /* Out of space part-way: keep what this handle wrote and report a short write. */
        if (e == KFS_ENOSPC && done > start_done) e = 0;
        if (e == 0) {
            if ((e = kfs_idirty(fs, &ir)) == 0) {
                if (offset + done > ir.di->size) ir.di->size = offset + done;
                ir.di->mtime_ns = ir.di->ctime_ns = kfs_now(fs);
            }
        }
        kfs_iput(fs, &ir);
        if (e < 0) done = start_done;
        if ((e = kfs_tx_end(fs, e)) < 0) break;
        if (done == start_done) break;   /* no progress (short write) */
    } while (done < len);
    if (done) return (int64_t)done;
    return e;
}

int kfs_truncate(struct kfs_fs *fs, kfs_ino_t ino, uint64_t size) {
    if (fs->error) return fs->error;
    if (fs->rdonly) return KFS_EROFS;
    int e = kfs_tx_begin(fs, KFS_CREDITS_DATA);
    if (e < 0) return e;
    struct kfs_iref ir;
    int more = 0;
    if ((e = kfs_iget(fs, ino, &ir)) < 0) return kfs_tx_end(fs, e);
    if ((e = check_file(&ir)) < 0 || (size > KFS_MAX_FILE_SIZE && (e = KFS_EFBIG))) {
        kfs_iput(fs, &ir);
        return kfs_tx_end(fs, e);
    }
    uint64_t old = ir.di->size;
    if (size != old) {
        if (size > old) e = kfs_zero_tail(fs, &ir, size);
        if (e == 0 && (e = kfs_idirty(fs, &ir)) == 0) {
            ir.di->size = size;
            ir.di->mtime_ns = ir.di->ctime_ns = kfs_now(fs);
        }
        if (e == 0 && size < old) {
            /* Small truncates finish in this handle; big ones park the inode on the orphan
             * list so a crash part-way still frees the rest at the next mount. */
            e = kfs_xtrim(fs, &ir, (size + KFS_BS - 1) / KFS_BS, TRIM_BUDGET, &more);
            if (e == 0 && more) e = kfs_orphan_add(fs, &ir);
        }
    }
    kfs_iput(fs, &ir);
    if ((e = kfs_tx_end(fs, e)) < 0) return e;
    if (more) return trim_finish(fs, ino, (size + KFS_BS - 1) / KFS_BS, 0);
    return 0;
}
