/* Memory-backed block device for the K36FS tests, with hooks to observe every write and
 * flush (the crash harness) and to inject I/O errors. Host-only. */
#ifndef MEMDEV_H
#define MEMDEV_H
#include <stdint.h>
#include <stddef.h>
#include "k36fs.h"

struct memdev {
    struct kfs_blockdev bd;
    uint8_t *data;
    uint64_t nblocks;
    uint64_t reads, writes, flushes;   /* counted per call */
    uint64_t blocks_written;
    /* hooks (may be NULL): called after the write has been applied to data[] */
    void (*on_write)(struct memdev *m, uint64_t blk, uint32_t count, const void *buf, void *ctx);
    void (*on_flush)(struct memdev *m, void *ctx);
    void *hook_ctx;
    /* error injection: fail the Nth write/read from now (0 = never) */
    uint64_t fail_write_at, fail_read_at;
};

int  memdev_init(struct memdev *m, uint64_t nblocks);              /* zero-filled */
int  memdev_init_from(struct memdev *m, const uint8_t *img, uint64_t nblocks);
void memdev_free(struct memdev *m);
#endif
