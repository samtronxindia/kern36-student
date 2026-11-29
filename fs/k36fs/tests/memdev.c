#include "memdev.h"
#include <stdlib.h>
#include <string.h>

static int md_read(void *ctx, uint64_t blk, uint32_t count, void *buf) {
    struct memdev *m = ctx;
    if (blk >= m->nblocks || count > m->nblocks - blk) return -1;
    m->reads++;
    if (m->fail_read_at && --m->fail_read_at == 0) return -1;
    memcpy(buf, m->data + blk * 4096, (size_t)count * 4096);
    return 0;
}

static int md_write(void *ctx, uint64_t blk, uint32_t count, const void *buf) {
    struct memdev *m = ctx;
    if (blk >= m->nblocks || count > m->nblocks - blk) return -1;
    m->writes++;
    if (m->fail_write_at && --m->fail_write_at == 0) return -1;
    memcpy(m->data + blk * 4096, buf, (size_t)count * 4096);
    m->blocks_written += count;
    if (m->on_write) m->on_write(m, blk, count, buf, m->hook_ctx);
    return 0;
}

static int md_flush(void *ctx) {
    struct memdev *m = ctx;
    m->flushes++;
    if (m->on_flush) m->on_flush(m, m->hook_ctx);
    return 0;
}

int memdev_init(struct memdev *m, uint64_t nblocks) {
    memset(m, 0, sizeof(*m));
    m->data = calloc(nblocks, 4096);
    if (!m->data) return -1;
    m->nblocks = nblocks;
    m->bd.ctx = m;
    m->bd.block_count = nblocks;
    m->bd.read = md_read;
    m->bd.write = md_write;
    m->bd.flush = md_flush;
    return 0;
}

int memdev_init_from(struct memdev *m, const uint8_t *img, uint64_t nblocks) {
    if (memdev_init(m, nblocks) < 0) return -1;
    memcpy(m->data, img, nblocks * 4096);
    return 0;
}

void memdev_free(struct memdev *m) {
    free(m->data);
    m->data = NULL;
}
