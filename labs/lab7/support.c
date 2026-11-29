/* Lab 7 helpers: block I/O on an image file, checksums, the revoke table. See lab7.h.
 * You do not need to change this file. */
#include "lab7.h"
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

uint32_t kfs_crc32c(uint32_t crc, const void *data, size_t len);   /* fs/k36fs/crc32c.c */
uint32_t kfs_block_csum(uint32_t seed, const void *blk);

int lab7_read(struct lab7_disk *d, uint64_t blk, void *buf) {
    if (blk >= d->nblocks) { fprintf(stderr, "lab7_read: block %llu is outside the volume\n", (unsigned long long)blk); return -1; }
    return pread(d->fd, buf, LAB7_BS, (off_t)(blk * LAB7_BS)) == LAB7_BS ? 0 : -1;
}

int lab7_write(struct lab7_disk *d, uint64_t blk, const void *buf) {
    if (blk >= d->nblocks) { fprintf(stderr, "lab7_write: block %llu is outside the volume\n", (unsigned long long)blk); return -1; }
    d->writes++;
    return pwrite(d->fd, buf, LAB7_BS, (off_t)(blk * LAB7_BS)) == LAB7_BS ? 0 : -1;
}

int lab7_flush(struct lab7_disk *d) { d->flushes++; return fsync(d->fd) == 0 ? 0 : -1; }

uint64_t lab7_log_block(struct lab7_disk *d, uint32_t pos) { return d->log_first + pos; }
uint32_t lab7_log_next(struct lab7_disk *d, uint32_t pos) { return pos + 1 == d->log_len ? 0 : pos + 1; }

uint32_t lab7_block_csum(struct lab7_disk *d, const void *blk) { return kfs_block_csum(d->seed, blk); }

uint32_t lab7_image_csum(struct lab7_disk *d, uint64_t seq, uint64_t target, const void *img) {
    uint32_t c = kfs_crc32c(d->seed, &seq, 8);
    c = kfs_crc32c(c, &target, 8);
    return kfs_crc32c(c, img, LAB7_BS);
}

uint32_t lab7_crc_start(struct lab7_disk *d) { return d->seed; }
uint32_t lab7_crc_add(struct lab7_disk *d, uint32_t crc, const void *blk) { (void)d; return kfs_crc32c(crc, blk, LAB7_BS); }

int lab7_target_ok(struct lab7_disk *d, uint64_t t) { return t == 0 || (t >= d->ag_start && t < d->nblocks); }

int lab7_write_jsb(struct lab7_disk *d, uint64_t generation, uint32_t tail_pos, uint64_t tail_seq) {
    uint8_t blk[LAB7_BS];
    memset(blk, 0, sizeof blk);
    struct kfs_djsuper *js = (struct kfs_djsuper *)blk;
    uint64_t where = d->jsb_blk + (generation & 1);
    js->h.magic = KFS_MAGIC_JSUPER;
    js->h.blocknr = where;
    js->generation = generation;
    js->version = KFS_VERSION;
    js->log_len = d->log_len;
    js->log_first = d->log_first;
    js->tail_seq = tail_seq;
    js->tail_pos = tail_pos;
    js->h.csum = kfs_block_csum(d->seed, blk);
    return lab7_write(d, where, blk);
}

void lab7_revokes_init(struct lab7_revokes *r) { memset(r, 0, sizeof *r); }

int lab7_revoke_add(struct lab7_revokes *r, uint64_t blk, uint64_t seq) {
    for (size_t i = 0; i < r->n; i++)
        if (r->blk[i] == blk) { if (seq > r->seq[i]) r->seq[i] = seq; return 0; }
    if (r->n == r->cap) {
        size_t nc = r->cap ? r->cap * 2 : 64;
        uint64_t *b = realloc(r->blk, nc * sizeof *b), *s = b ? realloc(r->seq, nc * sizeof *s) : NULL;
        if (!b || !s) return -1;
        r->blk = b; r->seq = s; r->cap = nc;
    }
    r->blk[r->n] = blk;
    r->seq[r->n++] = seq;
    return 0;
}

uint64_t lab7_revoked_by(const struct lab7_revokes *r, uint64_t blk) {
    for (size_t i = 0; i < r->n; i++) if (r->blk[i] == blk) return r->seq[i];
    return 0;
}

void lab7_revokes_free(struct lab7_revokes *r) { free(r->blk); free(r->seq); memset(r, 0, sizeof *r); }

void lab7_say(struct lab7_disk *d, const char *fmt, ...) {
    if (!d->verbose) return;
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
}

int lab7_open(struct lab7_disk *d, const char *path) {
    memset(d, 0, sizeof *d);
    d->fd = open(path, O_RDWR);
    if (d->fd < 0) { perror(path); return -1; }
    struct stat st;
    fstat(d->fd, &st);
    d->nblocks = (uint64_t)st.st_size / LAB7_BS;
    uint8_t blk[LAB7_BS];
    if (d->nblocks < 64 || lab7_read(d, 0, blk) < 0) { fprintf(stderr, "%s: too small\n", path); return -1; }
    const struct kfs_dsuper *s = (const struct kfs_dsuper *)blk;
    d->seed = kfs_crc32c(~0u, s->uuid, 16);
    if (s->h.magic != KFS_MAGIC_SUPER || s->h.csum != kfs_block_csum(d->seed, blk)) {
        fprintf(stderr, "%s: no valid K36FS superblock in block 0\n", path);
        return -1;
    }
    d->nblocks = s->block_count;
    d->jsb_blk = s->journal_start;
    d->log_first = s->journal_start + KFS_JSB_COPIES;
    d->log_len = s->journal_blocks - KFS_JSB_COPIES;
    d->ag_start = s->ag_start;
    return 0;
}

void lab7_close(struct lab7_disk *d) { if (d->fd >= 0) close(d->fd); d->fd = -1; }
