/* Lab 7: Journaling - crash recovery for K36FS (OSTEP chapter 42, "Crash Consistency:
 * FSCK and Journaling", section 42.3).
 *
 * Name: ____________________          (write your name here)
 *
 * After a crash, the journal (the log) may hold transactions that were COMMITTED (their
 * commit block reached the disk) but not yet CHECKPOINTED (their blocks were not yet written
 * to their home locations). Recovery = redo logging: scan the log from its tail, find the
 * committed transactions, and write ("replay") their block images to the home locations,
 * in order. A transaction without a valid commit block is ignored: it never happened.
 *
 * You write five functions. They are used by the host tool k36fs-replay (labs/lab7/main.c);
 * the kernel and fsck/k36fs-debug keep using the reference recovery (prebuilt). Build and
 * test with  make -C labs/lab7 O=$PWD/build test  (see the handout).
 *
 * All block I/O and checksums go through the helpers in lab7.h.
 */
#include "lab7.h"
#include <stdlib.h>
#include <string.h>

/* ---- 1. the journal superblock ------------------------------------------------------
 * There are two copies (blocks d->jsb_blk + 0 and + 1). Every checkpoint writes the next
 * generation into copy (generation & 1), so if a crash tears one copy, the other is still
 * valid. Pseudo-code:
 *     best = none
 *     for k in 0, 1:
 *         read block d->jsb_blk + k;  js = (struct kfs_djsuper *)block
 *         the copy is valid if:  js->h.magic == KFS_MAGIC_JSUPER
 *                           and js->h.blocknr == d->jsb_blk + k     (it is where it belongs)
 *                           and js->h.csum == lab7_block_csum(d, block)
 *                           and (js->generation & 1) == k
 *         keep the valid copy with the HIGHEST generation
 *     if no valid copy: return -1
 *     out->copy, out->generation, out->tail_seq, out->tail_pos = the values of that copy
 *     return 0
 */
int lab7_read_jsb(struct lab7_disk *d, struct lab7_jsb *out) {
   /* TODO(lab 7, step 1) */
   (void)d; (void)out;
   return -1;
}

/* ---- 2. is this a valid journal record? ------------------------------------------------
 * blk is the block read from log position pos; seq is the transaction we expect there.
 * Return its magic (KFS_MAGIC_JDESC, KFS_MAGIC_JREVOKE or KFS_MAGIC_JCOMMIT) if all of
 * these hold, else 0:
 *     h->magic is one of those three
 *     h->blocknr == lab7_log_block(d, pos)      (not a stale copy of another position)
 *     h->owner == seq                            (belongs to THIS transaction, not an older
 *                                                 one that happened to be left in the log)
 *     h->csum == lab7_block_csum(d, blk)         (not torn or corrupted)
 *     a descriptor has 1 <= count <= KFS_JDESC_TAGS, a revoke block count <= KFS_JREVOKE_MAX
 */
uint32_t lab7_check_record(struct lab7_disk *d, uint32_t pos, const void *blk, uint64_t seq) {
   /* TODO(lab 7, step 2) */
   (void)d; (void)pos; (void)blk; (void)seq;
   return 0;
}

/* ---- 3. the scan --------------------------------------------------------------------
 * Find the committed transactions, oldest first. Pseudo-code:
 *     pos = jsb->tail_pos, seq = jsb->tail_seq, consumed = 0, ntx = 0
 *     loop:                                       (one transaction per iteration)
 *         start = pos, n = 0, crc = lab7_crc_start(d), committed = no
 *         while consumed + n < d->log_len:        (never read more than the whole log)
 *             read block at lab7_log_block(d, pos)
 *             m = lab7_check_record(d, pos, block, seq)
 *             if m == 0: stop this transaction (not committed)
 *             if m is a COMMIT block (c = (struct kfs_djcommit *)block):
 *                 committed only if n > 0 and c->nblocks == n and c->first_pos == start
 *                                and c->txn_crc == crc
 *                 n = n + 1, pos = lab7_log_next(d, pos), stop this transaction
 *             crc = lab7_crc_add(d, crc, block), n = n + 1, pos = lab7_log_next(d, pos)
 *             if m is a DESCRIPTOR (desc = (struct kfs_djdesc *)block):
 *                 for i in 0 .. desc->count - 1:   (its images follow it)
 *                     if consumed + n >= d->log_len: not committed, stop
 *                     read the image at pos
 *                     if lab7_image_csum(d, seq, desc->tags[i].target, image)
 *                             != desc->tags[i].csum: not committed, stop
 *                     crc = lab7_crc_add(d, crc, image), n = n + 1, pos = next
 *             (a REVOKE block needs nothing more here)
 *         if not committed: pos = start, and the scan is over
 *         txns[ntx] = {seq, start, n}, ntx = ntx + 1   (stop if ntx == max)
 *         consumed = consumed + n, seq = seq + 1
 *         if consumed >= d->log_len: the scan is over
 *     *end_pos = pos (where the next transaction would start), *end_seq = seq
 *     return ntx  (or -1 on an I/O error)
 */
int lab7_scan(struct lab7_disk *d, const struct lab7_jsb *jsb, struct lab7_txn *txns, int max,
              uint32_t *end_pos, uint64_t *end_seq) {
   /* TODO(lab 7, step 3) */
   (void)d; (void)txns; (void)max;
   *end_pos = jsb->tail_pos;
   *end_seq = jsb->tail_seq;
   return 0;
}

/* ---- 4. replay -------------------------------------------------------------------------
 * Revoke records: a block that was journalled as metadata in transaction T1, then freed
 * (revoked) in a later transaction T2, may now hold ordinary file data, which is NOT in the
 * journal. Replaying T1's old image would overwrite that data. So:
 *
 *     pass 1 (revokes): for every transaction t, walk its blocks (start at t.pos, t.nblocks
 *         - 1 blocks before the commit; a descriptor is followed by count images, skip
 *         them): for each REVOKE block, lab7_revoke_add(&rv, blocks[i], t.seq)
 *     pass 2 (replay), transactions IN ORDER (a later image of the same block must win):
 *         walk the blocks again; for each DESCRIPTOR, for each tag i (image at the next
 *         position):
 *             target = tags[i].target
 *             if !lab7_target_ok(d, target): skip it (never write the log or the jsb!)
 *             if lab7_revoked_by(&rv, target) > t.seq: skip it (revoked LATER)
 *             read the image, lab7_write(d, target, image)
 *     lab7_revokes_free(&rv); return 0 (or -1 on an I/O error)
 */
int lab7_replay(struct lab7_disk *d, const struct lab7_txn *txns, int ntx) {
   /* TODO(lab 7, step 4) */
   (void)d; (void)txns; (void)ntx;
   return 0;
}

/* ---- 5. the whole recovery ----------------------------------------------------------------
 *     read the journal superblock (step 1); if that fails: return -1
 *     ntx = scan (step 3) into an array of LAB7_MAX_TXNS transactions; if < 0: return -1
 *     if ntx == 0: return 0                      (nothing to do: change NOTHING on disk)
 *     replay (step 4); if it fails: return -1
 *     lab7_flush(d)                              (replayed blocks durable FIRST ...)
 *     mark the journal empty: lab7_write_jsb(d, generation + 1, end_pos, end_seq + 1)
 *         (the next sequence number jumps by 2, so a new transaction can never be confused
 *          with a torn remnant of transaction end_seq)
 *     lab7_flush(d)
 *     return ntx
 */
int lab7_recover(struct lab7_disk *d) {
   /* TODO(lab 7, step 5) */
   (void)d;
   return -1;          /* -1 = "not implemented yet" */
}
