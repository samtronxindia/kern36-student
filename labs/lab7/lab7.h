/* Lab 7 (journaling): the recovery you write in labs/lab7/recover.c and the helpers you may
 * call (labs/lab7/support.c). Read labs/lab7/handout.md and docs/k36fs.md section 7.
 *
 * A K36FS volume (4 KiB blocks):
 *
 *   block 0       jsb_blk, jsb_blk+1      log_first ... log_first+log_len-1    ag_start ...
 *  +------------+------------+---------+----------------------------------+-----------------
 *  | superblock | jsb copy 0 | copy 1  | the log (circular, positions     | the filesystem
 *  |            |            |         | 0 .. log_len-1)                  | ("home" blocks)
 *  +------------+------------+---------+----------------------------------+-----------------
 *
 * One transaction in the log (every block carries the 32-byte header struct kfs_bhdr:
 * magic, csum, blocknr = its own block number, owner = the transaction's sequence number):
 *
 *   | DESC | img | img | ... | DESC | img | ... | REVOKE | ... | COMMIT |
 *
 * The C structures are in fs/k36fs/kfs_disk.h: struct kfs_djsuper, kfs_djdesc (count +
 * tags[i].target / tags[i].csum), kfs_djrevoke (count + blocks[]), kfs_djcommit (nblocks,
 * txn_crc, first_pos). Magic numbers: KFS_MAGIC_JSUPER, _JDESC, _JREVOKE, _JCOMMIT. */
#ifndef LAB7_H
#define LAB7_H
#include <stdint.h>
#include <stddef.h>
#include "kfs_disk.h"

#define LAB7_BS 4096
#define LAB7_MAX_TXNS 4096

/* An open disk image. The geometry comes from its superblock. */
struct lab7_disk {
    int fd;
    uint64_t nblocks;      /* size of the volume in blocks */
    uint32_t seed;         /* checksum seed of this volume (every CRC starts from it) */
    uint64_t jsb_blk;      /* journal superblock copies: jsb_blk + 0 and jsb_blk + 1 */
    uint64_t log_first;    /* block number of log position 0 */
    uint32_t log_len;      /* number of positions in the circular log */
    uint64_t ag_start;     /* first block of the filesystem proper */
    uint64_t writes, flushes;
    int verbose;           /* -v: print what lab7_say() is given */
};

/* The journal superblock copy recovery starts from. */
struct lab7_jsb {
    int copy;              /* 0 or 1: which copy */
    uint64_t generation;
    uint64_t tail_seq;     /* sequence number of the first transaction to look at */
    uint32_t tail_pos;     /* log position where it starts */
};

/* One committed transaction found by the scan. */
struct lab7_txn {
    uint64_t seq;          /* its sequence number */
    uint32_t pos;          /* log position of its first block */
    uint32_t nblocks;      /* blocks it occupies, INCLUDING the commit block */
};

/* ---- you write these (labs/lab7/recover.c) ---------------------------------------- */
int lab7_read_jsb(struct lab7_disk *d, struct lab7_jsb *out);
uint32_t lab7_check_record(struct lab7_disk *d, uint32_t pos, const void *blk, uint64_t seq);
int lab7_scan(struct lab7_disk *d, const struct lab7_jsb *jsb, struct lab7_txn *txns, int max,
              uint32_t *end_pos, uint64_t *end_seq);
int lab7_replay(struct lab7_disk *d, const struct lab7_txn *txns, int ntx);
int lab7_recover(struct lab7_disk *d);

/* ---- helpers (labs/lab7/support.c) -------------------------------------------------- */
int lab7_read(struct lab7_disk *d, uint64_t blk, void *buf);          /* 0 or -1 */
int lab7_write(struct lab7_disk *d, uint64_t blk, const void *buf);   /* 0 or -1 */
int lab7_flush(struct lab7_disk *d);                                  /* make writes durable */
uint64_t lab7_log_block(struct lab7_disk *d, uint32_t pos);   /* log position -> block number */
uint32_t lab7_log_next(struct lab7_disk *d, uint32_t pos);    /* pos + 1, wrapping to 0 */
/* The header checksum a metadata block must carry (computed with the csum field read as 0). */
uint32_t lab7_block_csum(struct lab7_disk *d, const void *blk);
/* The checksum a descriptor tag must carry for image `img` of block `target` in transaction seq. */
uint32_t lab7_image_csum(struct lab7_disk *d, uint64_t seq, uint64_t target, const void *img);
/* The whole-transaction CRC: crc = lab7_crc_start(d), then crc = lab7_crc_add(d, crc, blk)
 * for every block of the transaction before the commit block, in log order. */
uint32_t lab7_crc_start(struct lab7_disk *d);
uint32_t lab7_crc_add(struct lab7_disk *d, uint32_t crc, const void *blk);
/* 1 if `target` may be written by a replay (the superblock or a filesystem block). */
int lab7_target_ok(struct lab7_disk *d, uint64_t target);
/* Write journal superblock copy (generation & 1) with these values. */
int lab7_write_jsb(struct lab7_disk *d, uint64_t generation, uint32_t tail_pos, uint64_t tail_seq);

/* Revoke table: block number -> highest sequence number that revoked it. */
struct lab7_revokes { uint64_t *blk, *seq; size_t n, cap; };
void lab7_revokes_init(struct lab7_revokes *r);
int lab7_revoke_add(struct lab7_revokes *r, uint64_t blk, uint64_t seq);  /* keeps the highest seq */
uint64_t lab7_revoked_by(const struct lab7_revokes *r, uint64_t blk);     /* 0 = never revoked */
void lab7_revokes_free(struct lab7_revokes *r);

/* printf-like trace, shown with `k36fs-replay -v`. */
void lab7_say(struct lab7_disk *d, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/* support.c: open/close an image file. */
int lab7_open(struct lab7_disk *d, const char *path);
void lab7_close(struct lab7_disk *d);
#endif
