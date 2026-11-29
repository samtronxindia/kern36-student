/* Block device layer: a static registry of disks and partitions plus bounds-checked I/O.
 *
 * Partitions are ordinary block devices whose ops translate (lba + start_lba) and forward to
 * the parent through block_read/block_write, so calling dev->ops directly on a partition is
 * just as safe as going through the wrappers. All I/O is synchronous (no scheduler yet) and
 * the kernel is single-CPU, so there is no locking; drivers must not be entered from IRQ
 * context. See docs/storage.md. */
#define K36_TRACE_KERNEL
#include <kernel/block.h>
#include <kernel/io.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/storage.h>
#include <kernel/string.h>
#include <kernel/timer.h>
#include <kernel/trace.h>
#include "../../user/include/k36_trace.h"

static struct block_device *devices[BLOCK_MAX_DEVICES];
static int ndevices;

void block_init(void) {
    ndevices = 0;
    memset(devices, 0, sizeof devices);
    kprintf("block: layer ready (max %d devices)\n", BLOCK_MAX_DEVICES);
}

int block_device_count(void) { return ndevices; }

struct block_device *block_get(int index) {
    return index >= 0 && index < ndevices ? devices[index] : NULL;
}

struct block_device *block_find(const char *name) {
    if (!name) return NULL;
    for (int i = 0; i < ndevices; i++)
        if (strcmp(devices[i]->name, name) == 0) return devices[i];
    return NULL;
}

static void format_size(char *out, size_t cap, uint64_t bytes) {
    if (bytes >= (10ULL << 30))
        ksnprintf(out, cap, "%lu GiB", (unsigned long)(bytes >> 30));
    else if (bytes >= (1ULL << 20))
        ksnprintf(out, cap, "%lu MiB", (unsigned long)(bytes >> 20));
    else
        ksnprintf(out, cap, "%lu KiB", (unsigned long)(bytes >> 10));
}

int block_register(struct block_device *dev) {
    if (!dev || !dev->name[0] || !dev->ops || !dev->ops->read) return BLK_EINVAL;
    /* Sector size: power of two, 512..64K (the NVMe LBA format allows up to 2^31 in theory,
     * but nothing real uses more than 4096). */
    if (dev->sector_size < 512 || dev->sector_size > 65536 ||
        (dev->sector_size & (dev->sector_size - 1))) {
        kprintf("block: %s: refusing sector size %u\n", dev->name, dev->sector_size);
        return BLK_EINVAL;
    }
    dev->name[sizeof dev->name - 1] = 0;
    dev->model[sizeof dev->model - 1] = 0;
    if (block_find(dev->name)) {
        kprintf("block: %s: name already registered\n", dev->name);
        return BLK_EINVAL;
    }
    if (ndevices >= BLOCK_MAX_DEVICES) {
        kprintf("block: %s: registry full (%d devices), not registered\n", dev->name, ndevices);
        return BLK_ENOMEM;
    }
    devices[ndevices++] = dev;

    char sz[24];
    format_size(sz, sizeof sz, dev->sector_count * dev->sector_size);
    if (dev->parent)
        kprintf("block: %s: %s, %u-byte sectors, start %lu of %s%s\n", dev->name, sz,
                dev->sector_size, (unsigned long)dev->start_lba, dev->parent->name,
                dev->read_only ? ", read-only" : "");
    else
        kprintf("block: %s: %s (%lu sectors), %u-byte sectors, model \"%s\"%s\n", dev->name, sz,
                (unsigned long)dev->sector_count, dev->sector_size, dev->model,
                dev->read_only ? ", read-only" : "");
    return 0;
}

/* Bounds check without overflow: lba + count <= sector_count. */
static int check_range(const struct block_device *dev, uint64_t lba, uint32_t count) {
    if (lba > dev->sector_count || count > dev->sector_count - lba) return BLK_ERANGE;
    return 0;
}

/* The three operations, without tracing. A partition's ops forward to these (not to
 * block_read/block_write/block_flush below), so one request makes ONE trace event pair, on
 * the device the caller named, in that device's own sector numbers. */
static int blk_read(struct block_device *dev, uint64_t lba, uint32_t count, void *buf) {
    if (!dev || !dev->ops || !dev->ops->read) return BLK_ENODEV;
    if (!buf) return BLK_EINVAL;
    int r = check_range(dev, lba, count);
    if (r) return r;
    if (count == 0) return 0;
    return dev->ops->read(dev, lba, count, buf);
}

static int blk_write(struct block_device *dev, uint64_t lba, uint32_t count, const void *buf) {
    if (!dev || !dev->ops) return BLK_ENODEV;
    if (!buf) return BLK_EINVAL;
    if (dev->read_only || !dev->ops->write) return BLK_EROFS;
    int r = check_range(dev, lba, count);
    if (r) return r;
    if (count == 0) return 0;
    return dev->ops->write(dev, lba, count, buf);
}

static int blk_flush(struct block_device *dev) {
    if (!dev || !dev->ops) return BLK_ENODEV;
    if (!dev->ops->flush) return 0; /* nothing cached (e.g. no volatile write cache) */
    return dev->ops->flush(dev);
}

/* Tracing (docs/observe-iosync.md): K36TR_EV_BLK_SUBMIT before the driver is called and
 * BLK_DONE when it returns. The drivers are synchronous, so a request's time is the
 * device's time. */
int block_read(struct block_device *dev, uint64_t lba, uint32_t count, void *buf) {
    struct trace_blk_state st;
    int traced = __builtin_expect(trace_on, 0) && dev && count &&
                 trace_blk_submit(&st, dev, K36TR_BLK_READ, lba, count);
    int r = blk_read(dev, lba, count, buf);
    if (__builtin_expect(traced, 0)) trace_blk_done(&st, dev, K36TR_BLK_READ, lba, count, r);
    return r;
}

int block_write(struct block_device *dev, uint64_t lba, uint32_t count, const void *buf) {
    struct trace_blk_state st;
    int traced = __builtin_expect(trace_on, 0) && dev && count &&
                 trace_blk_submit(&st, dev, K36TR_BLK_WRITE, lba, count);
    int r = blk_write(dev, lba, count, buf);
    if (__builtin_expect(traced, 0)) trace_blk_done(&st, dev, K36TR_BLK_WRITE, lba, count, r);
    return r;
}

int block_flush(struct block_device *dev) {
    struct trace_blk_state st;
    int traced = __builtin_expect(trace_on, 0) && dev &&
                 trace_blk_submit(&st, dev, K36TR_BLK_FLUSH, 0, 0);
    int r = blk_flush(dev);
    if (__builtin_expect(traced, 0)) trace_blk_done(&st, dev, K36TR_BLK_FLUSH, 0, 0, r);
    return r;
}

/* ---- Partition ops: translate and forward to the parent (which re-checks its bounds and
 * its own read_only flag, so a read-only disk makes all its partitions read-only). */
static int part_read(struct block_device *dev, uint64_t lba, uint32_t count, void *buf) {
    int r = check_range(dev, lba, count);
    if (r) return r;
    return blk_read(dev->parent, dev->start_lba + lba, count, buf);
}

static int part_write(struct block_device *dev, uint64_t lba, uint32_t count, const void *buf) {
    int r = check_range(dev, lba, count);
    if (r) return r;
    if (dev->read_only) return BLK_EROFS;
    return blk_write(dev->parent, dev->start_lba + lba, count, buf);
}

static int part_flush(struct block_device *dev) { return blk_flush(dev->parent); }

const struct block_ops block_partition_ops = { part_read, part_write, part_flush };

/* ---- DMA and polling helpers (declared in storage.h). */
int dma_alloc(struct dma_buf *b, size_t pages, int below_4g) {
    b->phys = 0; b->virt = NULL; b->pages = 0;
    uint64_t p = pmm_alloc_pages(pages);
    if (!p) {
        kprintf("storage: out of memory allocating %lu DMA pages\n", (unsigned long)pages);
        return BLK_ENOMEM;
    }
    if (below_4g && p + pages * PAGE_SIZE > (1ULL << 32)) {
        /* The pmm has no zone allocator; first fit normally hands out low memory first. */
        kprintf("storage: DMA pages at %lx are above 4 GiB and the controller is 32-bit only\n",
                (unsigned long)p);
        pmm_free_pages(p, pages);
        return BLK_ENOMEM;
    }
    b->phys = p;
    b->virt = phys_to_virt(p);
    b->pages = pages;
    memset(b->virt, 0, pages * PAGE_SIZE);
    return 0;
}

void dma_free(struct dma_buf *b) {
    if (b->phys) pmm_free_pages(b->phys, b->pages);
    b->phys = 0; b->virt = NULL; b->pages = 0;
}

uint64_t dma_virt_to_phys(const void *p) {
    uint64_t va = (uint64_t)p;
    /* HHDM addresses translate arithmetically; everything else walks the page tables. */
    if (va >= hhdm_offset && va - hhdm_offset < vmm_hhdm_limit())
        return va - hhdm_offset;
    return vmm_virt_to_phys(va);
}

void storage_deadline_start(struct storage_deadline *d, uint64_t timeout_ms) {
    d->end_ns = timer_ns() + timeout_ms * 1000000ULL;
    d->polls_left = timeout_ms * 1000 + 1;
}

int storage_deadline_expired(struct storage_deadline *d) {
    if (timer_ns() > d->end_ns) return 1;
    timer_udelay(1);
    return --d->polls_left == 0;
}

int storage_wait32(const volatile void *reg, uint32_t mask, uint32_t want, uint64_t timeout_ms) {
    struct storage_deadline dl;
    storage_deadline_start(&dl, timeout_ms);
    for (;;) {
        if ((mmio_read32((const void *)reg) & mask) == want) return 0;
        if (storage_deadline_expired(&dl)) break;
    }
    /* One last look: we may have been interrupted for a long time right before the check. */
    return (mmio_read32((const void *)reg) & mask) == want ? 0 : BLK_ETIMEDOUT;
}
