/* RAM-backed block devices ("ram0", "ram1", ...) with 512-byte sectors, for tests and as a
 * scratch volume. Backing store: physically contiguous pmm pages seen through the HHDM (no heap
 * fragmentation, no page-table growth); falls back to the kernel heap if no contiguous run is
 * free. Contents are zeroed and lost at reboot. Never freed (no unregister in the contract). */
#include <kernel/block.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/storage.h>
#include <kernel/string.h>

#define RAMDISK_SECTOR 512u

struct ramdisk {
    struct block_device dev;
    uint8_t *data;
    uint64_t sectors;   /* real size: never trust dev->sector_count for memory bounds */
};

static int ramdisk_count;

static int ram_read(struct block_device *dev, uint64_t lba, uint32_t count, void *buf) {
    struct ramdisk *rd = dev->ctx;
    if (lba > rd->sectors || count > rd->sectors - lba) return BLK_ERANGE;
    memcpy(buf, rd->data + lba * RAMDISK_SECTOR, (size_t)count * RAMDISK_SECTOR);
    return 0;
}

static int ram_write(struct block_device *dev, uint64_t lba, uint32_t count, const void *buf) {
    struct ramdisk *rd = dev->ctx;
    if (lba > rd->sectors || count > rd->sectors - lba) return BLK_ERANGE;
    memcpy(rd->data + lba * RAMDISK_SECTOR, buf, (size_t)count * RAMDISK_SECTOR);
    return 0;
}

static int ram_flush(struct block_device *dev) { (void)dev; return 0; }

static const struct block_ops ram_ops = { ram_read, ram_write, ram_flush };

struct block_device *ramdisk_create(uint64_t bytes) {
    if (bytes == 0 || bytes > (1ULL << 40)) return NULL;
    bytes = (bytes + RAMDISK_SECTOR - 1) & ~(uint64_t)(RAMDISK_SECTOR - 1);
    struct ramdisk *rd = kzalloc(sizeof *rd);
    if (!rd) return NULL;
    uint64_t pages = PAGE_ALIGN_UP(bytes) / PAGE_SIZE;
    uint64_t phys = pmm_alloc_pages(pages);
    if (phys) {
        rd->data = phys_to_virt(phys);
    } else {
        rd->data = kmalloc(bytes);
        if (!rd->data) {
            kprintf("ramdisk: cannot allocate %lu KiB\n", (unsigned long)(bytes >> 10));
            kfree(rd);
            return NULL;
        }
    }
    memset(rd->data, 0, bytes);
    ksnprintf(rd->dev.name, sizeof rd->dev.name, "ram%d", ramdisk_count);
    rd->dev.sector_size = RAMDISK_SECTOR;
    rd->sectors = bytes / RAMDISK_SECTOR;
    rd->dev.sector_count = rd->sectors;
    rd->dev.ops = &ram_ops;
    rd->dev.ctx = rd;
    strlcpy(rd->dev.model, "RAM disk", sizeof rd->dev.model);
    if (block_register(&rd->dev) != 0) {
        if (phys) pmm_free_pages(phys, pages);
        else kfree(rd->data);
        kfree(rd);
        return NULL;
    }
    ramdisk_count++;
    return &rd->dev;
}
