/* fat.h - a small FAT32 filesystem core for kern36's /boot (the EFI System Partition).
 * Portable C (kernel/fs/fat/fat_core.c): the kernel uses it through kernel/fs/fat/fat_vfs.c;
 * the host test (tools/pkg/fattest/) compiles the same file against a disk image and checks
 * the result with fsck.fat and mtools. Inode-number based, like the K36FS library, so the
 * VFS glue is a thin table of functions.
 *
 * Supported: FAT32 (FAT12/16 are refused), long file names (VFAT, read and write; names
 * of up to 255 UTF-16 units, UTF-8 outside), 8.3 names with the NT lower-case flags,
 * read, write, create, unlink, mkdir, rmdir, rename (also over an existing file), truncate,
 * timestamps, the read-only attribute, FSInfo. Not supported: FAT12/16, symlinks, hard
 * links, owners and permissions (everything is owned by root, mode 0755), files of 4 GiB
 * or more (a FAT limit), unlink or rename-over of a file that is open (EBUSY).
 * Errors are negative Linux errno values. */
#ifndef KERN36_FAT_H
#define KERN36_FAT_H
#include <stddef.h>
#include <stdint.h>

#define FAT_ROOT_INO 1
#define FAT_NAME_MAX 255          /* bytes of UTF-8 */

struct fat_blockdev {
    void *ctx;
    uint32_t sector_size;          /* device sector size: 512 or 4096 */
    uint64_t sector_count;
    int (*read)(void *ctx, uint64_t lba, uint32_t count, void *buf);
    int (*write)(void *ctx, uint64_t lba, uint32_t count, const void *buf);
    int (*flush)(void *ctx);
};

struct fat_stat {
    uint64_t ino;
    int is_dir, readonly;
    uint64_t size, alloc_bytes;
    uint64_t mtime_ns, atime_ns, crtime_ns;
};

struct fat_statfs {
    uint32_t cluster_size;
    uint64_t total_clusters, free_clusters;
    char label[12];
};

struct fat_fs;
/* 0 if the device holds a FAT32 boot sector this code can mount. */
int fat_probe(const struct fat_blockdev *dev);
int fat_mount(const struct fat_blockdev *dev, int read_only, struct fat_fs **out);
int fat_unmount(struct fat_fs *fs);        /* syncs, frees fs even on error */
int fat_sync(struct fat_fs *fs);
void fat_set_clock(struct fat_fs *fs, uint64_t (*now_ns)(void));
int fat_statfs(struct fat_fs *fs, struct fat_statfs *out);

int fat_lookup(struct fat_fs *fs, uint64_t dir, const char *name, uint64_t *ino);
int fat_getattr(struct fat_fs *fs, uint64_t ino, struct fat_stat *st);
int fat_create(struct fat_fs *fs, uint64_t dir, const char *name, uint64_t *ino);
int fat_mkdir(struct fat_fs *fs, uint64_t dir, const char *name, uint64_t *ino);
int fat_unlink(struct fat_fs *fs, uint64_t dir, const char *name);
int fat_rmdir(struct fat_fs *fs, uint64_t dir, const char *name);
int fat_rename(struct fat_fs *fs, uint64_t odir, const char *oname, uint64_t ndir, const char *nname);
int64_t fat_read(struct fat_fs *fs, uint64_t ino, uint64_t off, void *buf, size_t len);
int64_t fat_write(struct fat_fs *fs, uint64_t ino, uint64_t off, const void *buf, size_t len);
int fat_truncate(struct fat_fs *fs, uint64_t ino, uint64_t size);
/* Directory entries one at a time, "." and ".." first. 1 with an entry, 0 at the end. */
int fat_readdir(struct fat_fs *fs, uint64_t dir, uint64_t *cookie, char name[FAT_NAME_MAX + 1],
                uint64_t *ino, int *is_dir);
int fat_set_readonly(struct fat_fs *fs, uint64_t ino, int ro);
int fat_set_mtime(struct fat_fs *fs, uint64_t ino, uint64_t mtime_ns);
/* Open files and working directories pin their inode (delta +1 / -1). */
int fat_hold(struct fat_fs *fs, uint64_t ino, int delta);
#endif
