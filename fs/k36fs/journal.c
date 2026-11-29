/* K36FS - the write-ahead journal.
 *
 * Physical block journaling with ordered data, in the tradition of ext3/ext4's JBD2 (see
 * docs/k36fs.md for the full protocol and the crash-safety argument). In brief:
 *
 *   handle      One filesystem operation. kfs_tx_begin(credits) .. kfs_tx_dirty(buf) ..
 *               kfs_tx_end(err). A failing operation rolls back every buffer it touched, so
 *               a transaction only ever contains whole operations.
 *   transaction Many handles batched together. Its blocks stay pinned in the cache until
 *               commit. Commit writes, at the log head:
 *                  [descriptor: targets + per-image CRCs][images...] (repeat)
 *                  [revoke blocks]   FLUSH   [commit block: seq, count, CRC of all]   FLUSH
 *               File data for newly allocated blocks was written by kfs_write before the
 *               commit started, so the first FLUSH also makes the data durable before any
 *               metadata that points to it can be (ordered mode).
 *   checkpoint  Write every committed block to its home location, FLUSH, then advance the
 *               log tail in the journal superblock, FLUSH. Only then may the log space be
 *               reused.
 *   recovery    Scan from the tail: accept transactions while descriptor/revoke/commit
 *               headers, every image CRC and the whole-transaction CRC are valid and the
 *               sequence numbers are consecutive; stop at the first that is not. Collect
 *               revoke records, then replay the accepted transactions in order, skipping any
 *               image of a block revoked by a later transaction.
 */
#include "kfs_internal.h"

static uint32_t div_up(uint32_t a, uint32_t b) { return (a + b - 1) / b; }

static uint32_t txn_blocks(uint32_t nbufs, uint32_t nrevokes) {
    /* descriptors + images + revoke blocks + commit */
    return div_up(nbufs, KFS_JDESC_TAGS) + nbufs + div_up(nrevokes, KFS_JREVOKE_MAX) + 1;
}

static uint32_t log_free(struct kfs_fs *fs) { return fs->j.log_len - fs->j.used; }

static uint64_t log_abs(struct kfs_fs *fs, uint32_t pos) { return fs->j.log_first + pos; }

static uint32_t log_next(struct kfs_fs *fs, uint32_t pos) {
    return pos + 1 == fs->j.log_len ? 0 : pos + 1;
}

static uint32_t image_csum(struct kfs_fs *fs, uint64_t seq, uint64_t target, const void *img) {
    uint32_t c = kfs_crc32c(fs->csum_seed, &seq, 8);
    c = kfs_crc32c(c, &target, 8);
    return kfs_crc32c(c, img, KFS_BS);
}

int kfs_jsb_write(struct kfs_fs *fs) {
    struct kfs_journal *j = &fs->j;
    uint8_t *blk = j->scratch;
    memset(blk, 0, KFS_BS);
    struct kfs_djsuper *js = (struct kfs_djsuper *)blk;
    uint64_t gen = ++j->jsb_gen;
    uint64_t where = j->jsb_blk + (gen & 1);
    js->h.magic = KFS_MAGIC_JSUPER;
    js->h.blocknr = where;
    js->generation = gen;
    js->version = KFS_VERSION;
    js->log_len = j->log_len;
    js->log_first = j->log_first;
    js->tail_seq = j->tail_seq;
    js->tail_pos = j->tail;
    js->h.csum = kfs_block_csum(fs->csum_seed, blk);
    return kfs_dev_write(fs, where, 1, blk);
}

static int set_error(struct kfs_fs *fs, int r) {
    if (r < 0 && !fs->error) {
        fs->error = KFS_EIO;
        kfs_log("k36fs: I/O error %d in the journal; filesystem is now read-only\n", r);
    }
    return r;
}

/* ------------------------------------------------------------------ handles */

uint32_t kfs_handle_room(struct kfs_fs *fs) {
    struct kfs_journal *j = &fs->j;
    return j->h_touched >= j->h_credits ? 0 : j->h_credits - j->h_touched;
}

int kfs_tx_begin(struct kfs_fs *fs, uint32_t credits) {
    struct kfs_journal *j = &fs->j;
    KFS_ASSERT(!j->in_handle);
    if (fs->error) return fs->error;
    if (fs->rdonly) return KFS_EROFS;
    if (credits > j->max_txn) credits = j->max_txn;
    int r = 0;
    uint32_t need = txn_blocks(j->txn_nbufs + credits, j->nrevokes + credits);
    if (need > j->max_txn || need > log_free(fs) || kfs_cache_pressure(fs)) {
        r = kfs_commit(fs);
        if (r < 0) return r;
        need = txn_blocks(credits, credits);
        if (need > log_free(fs) || kfs_cache_pressure(fs) ||
            j->nckpt > fs->cache.max_bufs / 2) {
            r = kfs_checkpoint(fs);
            if (r < 0) return r;
        }
    }
    j->in_handle = 1;
    j->h_credits = credits;
    j->h_touched = 0;
    j->h_revokes0 = j->nrevokes;
    kfs_list_init(&j->h_undo);
    fs->h_nfreed = 0;
    return 0;
}

int kfs_tx_dirty(struct kfs_fs *fs, struct kfs_buf *b) {
    struct kfs_journal *j = &fs->j;
    KFS_ASSERT(j->in_handle);
    if (!(b->flags & KFS_B_INUNDO)) {
        b->undo = kfs_malloc(KFS_BS);
        if (!b->undo) return KFS_ENOMEM;
        memcpy(b->undo, b->data, KFS_BS);
        b->undo_flags = b->flags;
        b->undo_type = b->type;
        b->undo_islot_ok = b->islot_ok;
        b->undo_islot_mod = b->islot_mod;
        b->flags |= KFS_B_INUNDO;
        b->refcnt++;
        kfs_list_add_tail(&j->h_undo, &b->undo_l);
    }
    if (!(b->flags & KFS_B_DIRTY)) {
        if (txn_blocks(j->txn_nbufs + 1, j->nrevokes) > log_free(fs)) {
            kfs_log("k36fs: transaction does not fit the journal (credits %u)\n",
                    (unsigned)j->h_credits);
            return KFS_ENOSPC;
        }
        b->flags |= KFS_B_DIRTY;
        kfs_list_add_tail(&j->txn_bufs, &b->txn);
        j->txn_nbufs++;
        j->h_touched++;
#ifndef KFS_KERNEL
        if (j->h_touched > j->h_credits)
            kfs_log("k36fs: handle exceeded its credits (%u > %u)\n",
                    (unsigned)j->h_touched, (unsigned)j->h_credits);
#endif
    }
    return 0;
}

int kfs_tx_revoke(struct kfs_fs *fs, uint64_t blk) {
    struct kfs_journal *j = &fs->j;
    KFS_ASSERT(j->in_handle);
    if (j->nrevokes == j->cap_revokes) {
        uint32_t nc = j->cap_revokes ? j->cap_revokes * 2 : 64;
        uint64_t *n = kfs_malloc(sizeof(uint64_t) * nc);
        if (!n) return KFS_ENOMEM;
        if (j->nrevokes) memcpy(n, j->revokes, sizeof(uint64_t) * j->nrevokes);
        kfs_free(j->revokes);
        j->revokes = n;
        j->cap_revokes = nc;
    }
    if (txn_blocks(j->txn_nbufs, j->nrevokes + 1) > log_free(fs)) return KFS_ENOSPC;
    j->revokes[j->nrevokes++] = blk;
    return 0;
}

static void ag_hint_refresh(struct kfs_fs *fs, struct kfs_buf *b) {
    const struct kfs_dag *ag = (const struct kfs_dag *)b->data;
    if (!(b->flags & KFS_B_VALID) || ag->h.magic != KFS_MAGIC_AGHDR || ag->ag_index >= fs->ag_count)
        return;
    fs->ag_free_blocks[ag->ag_index] = ag->free_blocks;
    fs->ag_free_inodes[ag->ag_index] = ag->free_inodes;
    fs->ag_dirs[ag->ag_index] = ag->used_dirs;
}

int kfs_tx_end(struct kfs_fs *fs, int err) {
    struct kfs_journal *j = &fs->j;
    KFS_ASSERT(j->in_handle);
    if (!err && j->txn_handles == 0)       /* the first handle of a new running transaction */
        KFS_TRACE_J(fs, KFS_TJ_BEGIN, j->next_seq, 0, 0, 0, 0);
#ifdef KFS_KERNEL
    uint32_t nth = j->txn_nbufs > j->h_touched ? j->txn_nbufs - j->h_touched : 0;  /* for the trace */
#endif
    while (!kfs_list_empty(&j->h_undo)) {
        struct kfs_buf *b = kfs_container_of(j->h_undo.next, struct kfs_buf, undo_l);
        kfs_list_del(&b->undo_l);
        if (!err && (b->flags & KFS_B_DIRTY) && !(b->undo_flags & KFS_B_DIRTY))
            KFS_TRACE_J(fs, KFS_TJ_BLOCK, j->next_seq, b->blk, ++nth, j->txn_nbufs,
                        j->nrevokes);          /* this handle added b to the transaction */
        if (err) {
            /* Roll the buffer back to how the handle found it, list membership included. */
            uint32_t was = b->undo_flags, is = b->flags;
            if ((is & KFS_B_DIRTY) && !(was & KFS_B_DIRTY)) { kfs_list_del(&b->txn); j->txn_nbufs--; }
            if (!(is & KFS_B_DIRTY) && (was & KFS_B_DIRTY)) { kfs_list_add_tail(&j->txn_bufs, &b->txn); j->txn_nbufs++; }
            if ((is & KFS_B_CKPT) && !(was & KFS_B_CKPT)) { kfs_list_del(&b->ckpt); j->nckpt--; }
            if (!(is & KFS_B_CKPT) && (was & KFS_B_CKPT)) { kfs_list_add_tail(&j->ckpt_bufs, &b->ckpt); j->nckpt++; }
            memcpy(b->data, b->undo, KFS_BS);
            b->flags = was;
            b->type = b->undo_type;
            b->islot_ok = b->undo_islot_ok;
            b->islot_mod = b->undo_islot_mod;
            if (b->type == KFS_BT_AGHDR) ag_hint_refresh(fs, b);
        }
        b->flags &= ~KFS_B_INUNDO;
        kfs_free(b->undo);
        b->undo = 0;
        b->refcnt--;
    }
    if (err) {
        j->nrevokes = j->h_revokes0;
        kfs_pending_abort(fs);
    } else {
#ifdef KFS_KERNEL
        for (uint32_t i = j->h_revokes0; i < j->nrevokes; i++)
            KFS_TRACE_J(fs, KFS_TJ_REVOKE, j->next_seq, j->revokes[i], i + 1, j->txn_nbufs,
                        j->nrevokes);
#endif
        kfs_pending_handle_done(fs);
        j->txn_handles++;
    }
    j->in_handle = 0;
    int r = 0;
    if (!err && j->commit_every && j->txn_handles >= j->commit_every) r = kfs_commit(fs);
    kfs_cache_shrink(fs);
    return err ? err : r;
}

/* ------------------------------------------------------------------ commit */

static void seal(struct kfs_fs *fs, struct kfs_buf *b, uint64_t seq) {
    if (b->type == KFS_BT_ITABLE) {
        for (uint32_t s = 0; s < KFS_INODES_PER_BLOCK; s++) {
            if (!(b->islot_mod & (1u << s))) continue;
            struct kfs_dinode *di = (struct kfs_dinode *)(b->data + s * KFS_INODE_SIZE);
            di->csum = kfs_inode_csum(fs->csum_seed, di->ino, di);
        }
        b->islot_mod = 0;
    } else if (b->type != KFS_BT_RAW) {
        struct kfs_bhdr *h = (struct kfs_bhdr *)b->data;
        h->seq = seq;
        h->csum = kfs_block_csum(fs->csum_seed, b->data);
    }
}

int kfs_commit(struct kfs_fs *fs) {
    struct kfs_journal *j = &fs->j;
    KFS_ASSERT(!j->in_handle);
    if (fs->error) return fs->error;
    if (j->txn_nbufs == 0 && j->nrevokes == 0) { j->txn_handles = 0; return 0; }
    uint64_t seq = j->next_seq;
    uint32_t total = txn_blocks(j->txn_nbufs, j->nrevokes);   /* includes the commit block */
    if (total > log_free(fs)) {
        kfs_log("k36fs: commit of %u blocks does not fit the log\n", (unsigned)total);
        return set_error(fs, KFS_EIO);
    }
    uint32_t pos = j->head, first = j->head;
    uint32_t crc = fs->csum_seed;
    KFS_TRACE_J(fs, KFS_TJ_COMMIT_START, seq, first, total, j->txn_nbufs, j->nrevokes);
    uint8_t *s = j->scratch;
    int r;

    for (struct kfs_link *l = j->txn_bufs.next; l != &j->txn_bufs; l = l->next)
        seal(fs, kfs_container_of(l, struct kfs_buf, txn), seq);

    /* 1. descriptor blocks, each followed by the images it describes */
    struct kfs_link *l = j->txn_bufs.next;
    while (l != &j->txn_bufs) {
        struct kfs_djdesc *d = (struct kfs_djdesc *)s;
        memset(s, 0, KFS_BS);
        d->h.magic = KFS_MAGIC_JDESC;
        d->h.blocknr = log_abs(fs, pos);
        d->h.owner = seq;
        d->h.seq = seq;
        struct kfs_link *l2 = l;
        uint32_t n = 0;
        for (; l2 != &j->txn_bufs && n < KFS_JDESC_TAGS; l2 = l2->next, n++) {
            struct kfs_buf *b = kfs_container_of(l2, struct kfs_buf, txn);
            d->tags[n].target = b->blk;
            d->tags[n].csum = image_csum(fs, seq, b->blk, b->data);
        }
        d->count = n;
        d->h.csum = kfs_block_csum(fs->csum_seed, s);
        crc = kfs_crc32c(crc, s, KFS_BS);
        if ((r = kfs_dev_write(fs, log_abs(fs, pos), 1, s)) < 0) return set_error(fs, r);
        pos = log_next(fs, pos);
        for (; l != l2; l = l->next) {
            struct kfs_buf *b = kfs_container_of(l, struct kfs_buf, txn);
            crc = kfs_crc32c(crc, b->data, KFS_BS);
            if ((r = kfs_dev_write(fs, log_abs(fs, pos), 1, b->data)) < 0) return set_error(fs, r);
            pos = log_next(fs, pos);
        }
    }
    /* 2. revoke records */
    for (uint32_t i = 0; i < j->nrevokes;) {
        struct kfs_djrevoke *rv = (struct kfs_djrevoke *)s;
        memset(s, 0, KFS_BS);
        rv->h.magic = KFS_MAGIC_JREVOKE;
        rv->h.blocknr = log_abs(fs, pos);
        rv->h.owner = seq;
        rv->h.seq = seq;
        uint32_t n = 0;
        for (; i < j->nrevokes && n < KFS_JREVOKE_MAX; i++, n++) rv->blocks[n] = j->revokes[i];
        rv->count = n;
        rv->h.csum = kfs_block_csum(fs->csum_seed, s);
        crc = kfs_crc32c(crc, s, KFS_BS);
        if ((r = kfs_dev_write(fs, log_abs(fs, pos), 1, s)) < 0) return set_error(fs, r);
        pos = log_next(fs, pos);
    }
    /* 3. barrier: file data (written earlier by kfs_write) and the log body are durable
     *    before the commit record can be. */
    if ((r = kfs_dev_flush(fs)) < 0) return set_error(fs, r);
    KFS_TRACE_J(fs, KFS_TJ_LOG_BODY, seq, first, pos, j->txn_nbufs, j->nrevokes);
    /* 4. the commit record, then a second barrier: after it the transaction is durable and
     *    its blocks may be written in place (checkpoint). */
    struct kfs_djcommit *c = (struct kfs_djcommit *)s;
    memset(s, 0, KFS_BS);
    c->h.magic = KFS_MAGIC_JCOMMIT;
    c->h.blocknr = log_abs(fs, pos);
    c->h.owner = seq;
    c->h.seq = seq;
    c->nblocks = total - 1;
    c->txn_crc = crc;
    c->commit_time_ns = kfs_now(fs);
    c->first_pos = first;
    c->h.csum = kfs_block_csum(fs->csum_seed, s);
    if ((r = kfs_dev_write(fs, log_abs(fs, pos), 1, s)) < 0) return set_error(fs, r);
    KFS_TRACE_J(fs, KFS_TJ_COMMIT_RECORD, seq, pos, crc, j->txn_nbufs, j->nrevokes);
    pos = log_next(fs, pos);
    if ((r = kfs_dev_flush(fs)) < 0) return set_error(fs, r);
    KFS_TRACE_J(fs, KFS_TJ_COMMIT_DONE, seq, first, total, j->txn_nbufs, j->nrevokes);

    /* The running transaction's buffers now wait for the checkpoint. */
    while (!kfs_list_empty(&j->txn_bufs)) {
        struct kfs_buf *b = kfs_container_of(j->txn_bufs.next, struct kfs_buf, txn);
        kfs_list_del(&b->txn);
        b->flags &= ~KFS_B_DIRTY;
        if (!(b->flags & KFS_B_CKPT)) {
            b->flags |= KFS_B_CKPT;
            kfs_list_add_tail(&j->ckpt_bufs, &b->ckpt);
            j->nckpt++;
        }
    }
    j->txn_nbufs = 0;
    j->nrevokes = 0;
    j->txn_handles = 0;
    j->used += total;
    j->head = pos;
    j->next_seq++;
    j->commits++;
    kfs_pending_clear(fs);   /* blocks freed by this transaction may now be reused */
    return 0;
}

/* ------------------------------------------------------------------ checkpoint */

int kfs_checkpoint(struct kfs_fs *fs) {
    struct kfs_journal *j = &fs->j;
    KFS_ASSERT(!j->in_handle);
    if (fs->error) return fs->error;
    KFS_ASSERT(j->txn_nbufs == 0 && j->nrevokes == 0);
    if (j->used == 0 && j->nckpt == 0) return 0;
    int r;
    KFS_TRACE_J(fs, KFS_TJ_CKPT_BEGIN, j->tail_seq, j->tail, j->used, j->nckpt, 0);
    for (struct kfs_link *l = j->ckpt_bufs.next; l != &j->ckpt_bufs; l = l->next) {
        struct kfs_buf *b = kfs_container_of(l, struct kfs_buf, ckpt);
        if ((r = kfs_dev_write(fs, b->blk, 1, b->data)) < 0) return set_error(fs, r);
    }
    /* Home locations durable before the log forgets them. */
    if ((r = kfs_dev_flush(fs)) < 0) return set_error(fs, r);
    KFS_TRACE_J(fs, KFS_TJ_CKPT_HOME, j->tail_seq, j->tail, j->used, j->nckpt, 0);
    while (!kfs_list_empty(&j->ckpt_bufs)) {
        struct kfs_buf *b = kfs_container_of(j->ckpt_bufs.next, struct kfs_buf, ckpt);
        kfs_list_del(&b->ckpt);
        b->flags &= ~KFS_B_CKPT;
    }
    j->nckpt = 0;
    j->tail = j->head;
    j->used = 0;
    j->tail_seq = j->next_seq;
    if ((r = kfs_jsb_write(fs)) < 0) return set_error(fs, r);
    /* The new tail is durable before the freed log space is overwritten. */
    if ((r = kfs_dev_flush(fs)) < 0) return set_error(fs, r);
    j->checkpoints++;
    KFS_TRACE_J(fs, KFS_TJ_CKPT_END, j->tail_seq, j->tail, 0, 0, 0);
    kfs_cache_shrink(fs);
    return 0;
}

/* ------------------------------------------------------------------ recovery */
/* kfs_journal_scan() and kfs_journal_load() live in journal_recover.c (lab 7 of the course
 * asks students to write them, so that file ships prebuilt in the student tree). */

/* mkfs: an empty journal (both superblock copies valid). Log position 0 is zeroed so no
 * stale record can match the tail. */
int kfs_journal_reset(struct kfs_fs *fs, struct kfs_blockdev *dev, uint64_t jstart,
                      uint32_t jblocks, uint32_t seed, uint64_t first_seq) {
    struct kfs_journal *j = &fs->j;
    (void)dev; (void)seed;
    j->jsb_blk = jstart;
    j->jsb_gen = 0;
    j->log_first = jstart + KFS_JSB_COPIES;
    j->log_len = jblocks - KFS_JSB_COPIES;
    j->head = j->tail = 0;
    j->used = 0;
    j->tail_seq = j->next_seq = first_seq;
    memset(j->scratch, 0, KFS_BS);
    int r = kfs_dev_write(fs, j->log_first, 1, j->scratch);
    if (r < 0) return r;
    if ((r = kfs_jsb_write(fs)) < 0) return r;      /* generation 1 -> slot 1 */
    return kfs_jsb_write(fs);                         /* generation 2 -> slot 0 */
}

void kfs_journal_destroy(struct kfs_fs *fs) {
    struct kfs_journal *j = &fs->j;
    kfs_free(j->revokes);
    j->revokes = 0;
    kfs_free(j->scratch);
    j->scratch = 0;
}
