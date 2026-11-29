/* Storage internals shared by kernel/block/ and the AHCI/NVMe drivers. Owned by STORAGE.
 * Users of the block layer only need <kernel/block.h>; the error codes below are what
 * block_read/block_write/block_flush return (same values as KFS_E* / Linux errno). */
#ifndef KERNEL_STORAGE_H
#define KERNEL_STORAGE_H
#include <stddef.h>
#include <stdint.h>
#include <kernel/block.h>

/* Negative return codes of the block layer and drivers. */
#define BLK_EIO        (-5)    /* device reported an error, or the controller is dead */
#define BLK_ENODEV     (-19)   /* NULL device / no ops */
#define BLK_ENOMEM     (-12)
#define BLK_EINVAL     (-22)   /* bad argument, NULL buffer */
#define BLK_EROFS      (-30)   /* write to a read-only device or partition */
#define BLK_ERANGE     (-34)   /* lba/count outside the device */
#define BLK_ETIMEDOUT  (-110)  /* command did not complete in time (logged) */

#define BLOCK_MAX_DEVICES 32

/* Uncomment to build the destructive storage self-test (see kernel/block/selftest.c and
 * docs/storage.md). It writes to a ramdisk and to STORAGE_SELFTEST_DEV only. */
/* #define STORAGE_SELFTEST */
#ifndef STORAGE_SELFTEST_DEV
#define STORAGE_SELFTEST_DEV "ahci1"  /* scratch disk: $(O)/k36fs.img in a private build */
#endif
void storage_selftest(void);           /* called at the end of nvme_init when enabled */

/* block.c: ops given to partition devices (translate and forward to the parent). */
extern const struct block_ops block_partition_ops;

/* gpt.c */
uint32_t crc32_ieee(uint32_t crc, const void *data, size_t len); /* start with crc = 0 */
void guid_to_string(const uint8_t g[16], char out[37]);          /* mixed-endian, upper case */

/* DMA helpers. pmm pages are always inside the HHDM (vmm_hhdm_limit >= end of RAM). */
struct dma_buf {
    uint64_t phys;
    void *virt;
    size_t pages;
};
/* Zeroed, physically contiguous pages. If below_4g and the allocation lands above 4 GiB it is
 * freed and the call fails (logged): AHCI controllers without S64A cannot reach it. */
int dma_alloc(struct dma_buf *b, size_t pages, int below_4g);
void dma_free(struct dma_buf *b);
/* Physical address of a kernel virtual address (HHDM, heap, kernel image or stack). 0 if
 * unmapped. */
uint64_t dma_virt_to_phys(const void *p);

/* Deadlines for polling loops. Bounded twice: by timer_ns() and by a poll count with a 1 us
 * busy-wait per poll, so a wait still ends if the timer never started (timer_ns() == 0). */
struct storage_deadline {
    uint64_t end_ns;
    uint64_t polls_left;
};
void storage_deadline_start(struct storage_deadline *d, uint64_t timeout_ms);
int storage_deadline_expired(struct storage_deadline *d); /* also performs the poll delay */

/* Polling helper: spins (with pause) until (mmio_read32(reg) & mask) == want or timeout_ms
 * elapses. Returns 0 on success, BLK_ETIMEDOUT otherwise. */
int storage_wait32(const volatile void *reg, uint32_t mask, uint32_t want, uint64_t timeout_ms);
#endif
