/* Block device layer. Implemented by STORAGE (kernel/block/, kernel/drivers/ahci.c, nvme.c). */
#ifndef KERNEL_BLOCK_H
#define KERNEL_BLOCK_H
#include <stddef.h>
#include <stdint.h>

struct block_device;
struct block_ops {
    /* Synchronous. lba/count are in units of sector_size. buf is any kernel virtual address
     * (not necessarily page aligned or physically contiguous; drivers bounce if they must).
     * Return 0 or a negative error. */
    int (*read)(struct block_device *dev, uint64_t lba, uint32_t count, void *buf);
    int (*write)(struct block_device *dev, uint64_t lba, uint32_t count, const void *buf);
    int (*flush)(struct block_device *dev); /* durable on return (FLUSH CACHE); may be NULL */
};

struct block_device {
    char name[16];              /* "ahci0", "nvme0n1", "ahci0p2", "ram0" */
    uint32_t sector_size;       /* 512 or 4096 */
    uint64_t sector_count;
    const struct block_ops *ops;
    void *ctx;                  /* driver private */
    /* Partitions: */
    struct block_device *parent; /* NULL for whole disks */
    uint64_t start_lba;          /* offset within parent */
    uint8_t part_type_guid[16];  /* GPT type GUID (mixed-endian, as on disk); zero if none */
    char model[41];              /* whole disks: model string, may be "" */
    int read_only;
};

/* GPT partition type for K36FS: 4B333646-5331-4B45-8000-4B45524E3336, bytes as stored on disk. */
#define K36FS_GPT_TYPE_GUID { 0x46, 0x36, 0x33, 0x4B, 0x31, 0x53, 0x45, 0x4B, \
                                0x80, 0x00, 0x4B, 0x45, 0x52, 0x4E, 0x33, 0x36 }

void block_init(void);
int block_register(struct block_device *dev);   /* dev must stay allocated; logs it; 0 ok */
int block_scan_partitions(struct block_device *disk); /* GPT (and protective/legacy MBR); registers children; returns count */
int block_device_count(void);
struct block_device *block_get(int index);
struct block_device *block_find(const char *name);
/* Bounds-checked wrappers; partitions are translated to their parent. */
int block_read(struct block_device *dev, uint64_t lba, uint32_t count, void *buf);
int block_write(struct block_device *dev, uint64_t lba, uint32_t count, const void *buf);
int block_flush(struct block_device *dev);

/* Controller drivers: probe PCI, register every disk found, scan partitions. Return disks found. */
int ahci_init(void);
int nvme_init(void);
/* RAM-backed disk for tests: registers "ramN" of the given size. */
struct block_device *ramdisk_create(uint64_t bytes);
#endif
