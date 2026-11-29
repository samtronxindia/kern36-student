/* fat_vfs.c - the FAT32 core (fat_core.c) as a VFS filesystem type, "vfat".
 * Mounted on /boot by /sbin/mountboot (mount(2) with type "vfat") so that the kernel and
 * bootloader packages can update the EFI System Partition. FAT has no owners, modes or
 * links: everything appears owned by root with mode 0755 (0555 with the read-only
 * attribute); chown to root and chmod are accepted (chmod sets/clears the read-only
 * attribute from the owner-write bit), symlink and link fail with EPERM. See fat.h and
 * docs/packages.md ("The FAT driver"). */
#include <kernel/vfs.h>
#include <kernel/block.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/string.h>
#include "fat.h"

#define FS(m) ((struct fat_fs *)(m)->fs)

static int bd_read(void *ctx, uint64_t lba, uint32_t n, void *buf) { return block_read(ctx, lba, n, buf); }
static int bd_write(void *ctx, uint64_t lba, uint32_t n, const void *buf) { return block_write(ctx, lba, n, buf); }
static int bd_flush(void *ctx) { return block_flush(ctx); }

static void make_dev(struct block_device *bd, struct fat_blockdev *d) {
    d->ctx = bd;
    d->sector_size = bd->sector_size;
    d->sector_count = bd->sector_count;
    d->read = bd_read;
    d->write = bd_write;
    d->flush = bd_flush;
}

static int f_lookup(struct vfs_mount *m, vfs_ino_t dir, const char *name, vfs_ino_t *out) {
    uint64_t i;
    int r = fat_lookup(FS(m), dir, name, &i);
    if (r == 0) *out = i;
    return r;
}

static int f_getattr(struct vfs_mount *m, vfs_ino_t ino, struct vfs_stat *st) {
    struct fat_stat s;
    int r = fat_getattr(FS(m), ino, &s);
    if (r < 0) return r;
    struct fat_statfs fsst;
    fat_statfs(FS(m), &fsst);
    memset(st, 0, sizeof *st);
    st->ino = ino;
    st->mode = (s.is_dir ? VFS_S_IFDIR : VFS_S_IFREG) | (s.readonly ? 0555u : 0755u);
    st->nlink = s.is_dir ? 2 : 1;
    st->size = s.size;
    st->blksize = fsst.cluster_size;
    st->blocks = s.alloc_bytes / fsst.cluster_size;
    st->mtime_ns = st->ctime_ns = s.mtime_ns;
    st->atime_ns = s.atime_ns;
    st->crtime_ns = s.crtime_ns;
    return 0;
}

static int f_create(struct vfs_mount *m, vfs_ino_t dir, const char *name, uint32_t perm, vfs_ino_t *out) {
    uint64_t i;
    int r = fat_create(FS(m), dir, name, &i);
    if (r == 0) {
        if (out) *out = i;
        if (!(perm & 0200)) fat_set_readonly(FS(m), i, 1);
    }
    return r;
}

static int f_mkdir(struct vfs_mount *m, vfs_ino_t dir, const char *name, uint32_t perm, vfs_ino_t *out) {
    (void)perm;
    uint64_t i;
    int r = fat_mkdir(FS(m), dir, name, &i);
    if (r == 0 && out) *out = i;
    return r;
}

static int f_symlink(struct vfs_mount *m, vfs_ino_t dir, const char *name, const char *target) {
    (void)m; (void)dir; (void)name; (void)target;
    return -VFS_EPERM;                       /* FAT cannot store symbolic links */
}
static int f_readlink(struct vfs_mount *m, vfs_ino_t ino, char *buf, size_t cap) {
    (void)m; (void)ino; (void)buf; (void)cap;
    return -VFS_EINVAL;
}
static int f_link(struct vfs_mount *m, vfs_ino_t dir, const char *name, vfs_ino_t target) {
    (void)m; (void)dir; (void)name; (void)target;
    return -VFS_EPERM;
}
static int f_unlink(struct vfs_mount *m, vfs_ino_t dir, const char *name) { return fat_unlink(FS(m), dir, name); }
static int f_rmdir(struct vfs_mount *m, vfs_ino_t dir, const char *name) { return fat_rmdir(FS(m), dir, name); }
static int f_rename(struct vfs_mount *m, vfs_ino_t od, const char *on, vfs_ino_t nd, const char *nn) {
    return fat_rename(FS(m), od, on, nd, nn);
}
static int64_t f_read(struct vfs_mount *m, vfs_ino_t ino, uint64_t off, void *buf, size_t len) {
    return fat_read(FS(m), ino, off, buf, len);
}
static int64_t f_write(struct vfs_mount *m, vfs_ino_t ino, uint64_t off, const void *buf, size_t len) {
    return fat_write(FS(m), ino, off, buf, len);
}
static int f_truncate(struct vfs_mount *m, vfs_ino_t ino, uint64_t size) { return fat_truncate(FS(m), ino, size); }

static int f_readdir(struct vfs_mount *m, vfs_ino_t dir, uint64_t *cookie, struct vfs_dirent *out) {
    static char name[FAT_NAME_MAX + 1];      /* keep it off the small kernel stack */
    uint64_t ino;
    int isdir;
    int r = fat_readdir(FS(m), dir, cookie, name, &ino, &isdir);
    if (r <= 0) return r;
    out->ino = ino;
    out->type = isdir ? VFS_S_IFDIR : VFS_S_IFREG;
    strlcpy(out->name, name, sizeof out->name);
    return 1;
}

static int f_sync(struct vfs_mount *m) { return fat_sync(FS(m)); }

static int f_statfs(struct vfs_mount *m, struct vfs_statfs *out) {
    struct fat_statfs s;
    fat_statfs(FS(m), &s);
    memset(out, 0, sizeof *out);
    strlcpy(out->fstype, "vfat", sizeof out->fstype);
    strlcpy(out->device, m->dev ? m->dev->name : "?", sizeof out->device);
    strlcpy(out->label, s.label, sizeof out->label);
    /* report in units of at least 4 KiB (callers divide the block size by 1024) */
    uint32_t unit = s.cluster_size >= 4096 ? s.cluster_size : 4096;
    out->block_size = unit;
    out->total_blocks = s.total_clusters * s.cluster_size / unit;
    out->free_blocks = s.free_clusters * s.cluster_size / unit;
    out->read_only = m->read_only;
    return 0;
}

static int f_unmount(struct vfs_mount *m) {
    int r = fat_unmount(FS(m));
    m->fs = 0;
    return r;
}

static int f_hold(struct vfs_mount *m, vfs_ino_t ino) { return fat_hold(FS(m), ino, 1); }
static int f_release(struct vfs_mount *m, vfs_ino_t ino) { return fat_hold(FS(m), ino, -1); }
static int f_chmod(struct vfs_mount *m, vfs_ino_t ino, uint32_t perm) {
    return fat_set_readonly(FS(m), ino, !(perm & 0200));
}
static void f_set_creds(struct vfs_mount *m, uint32_t uid, uint32_t gid) { (void)m; (void)uid; (void)gid; }
static int f_chown(struct vfs_mount *m, vfs_ino_t ino, uint32_t uid, uint32_t gid) {
    (void)m; (void)ino;
    /* only "root:root", which is what every file already is */
    if ((uid != 0 && uid != (uint32_t)-1) || (gid != 0 && gid != (uint32_t)-1)) return -VFS_EPERM;
    return 0;
}
static int f_utimens(struct vfs_mount *m, vfs_ino_t ino, uint64_t atime_ns, uint64_t mtime_ns) {
    (void)atime_ns;
    if (mtime_ns == VFS_TIME_KEEP) return 0;
    return fat_set_mtime(FS(m), ino, mtime_ns);
}

static const struct vfs_fs_ops fat_ops = {
    .name = "vfat",
    .lookup = f_lookup, .getattr = f_getattr, .create = f_create, .mkdir = f_mkdir,
    .symlink = f_symlink, .readlink = f_readlink, .link = f_link, .unlink = f_unlink,
    .rmdir = f_rmdir, .rename = f_rename, .read = f_read, .write = f_write,
    .truncate = f_truncate, .readdir = f_readdir, .sync = f_sync, .statfs = f_statfs,
    .unmount = f_unmount, .hold = f_hold, .release = f_release, .chmod = f_chmod,
    .set_creds = f_set_creds, .chown = f_chown, .utimens = f_utimens,
};

static int t_probe(struct block_device *dev) {
    struct fat_blockdev d;
    make_dev(dev, &d);
    return fat_probe(&d) == 0 ? 0 : -VFS_EINVAL;
}

static int t_mount(struct block_device *dev, unsigned flags, struct vfs_mount *m) {
    struct fat_blockdev d;
    make_dev(dev, &d);
    int ro = (flags & VFS_MOUNT_RDONLY) || dev->read_only;
    struct fat_fs *fs;
    int r = fat_mount(&d, ro, &fs);
    if (r < 0) return r;
    vfs_now_ns();
    fat_set_clock(fs, vfs_now_ns);
    m->ops = &fat_ops;
    m->fs = fs;
    m->priv = 0;
    m->dev = dev;
    m->root = FAT_ROOT_INO;
    m->read_only = ro;
    return 0;
}

static const struct vfs_fstype fat_type = { "vfat", t_probe, t_mount };
const struct vfs_fstype *vfs_fat_type(void) { return &fat_type; }
