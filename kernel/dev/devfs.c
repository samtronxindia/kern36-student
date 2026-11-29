/* devfs: a tiny read-only filesystem, mounted on /dev, that lists the device nodes.
 *
 * Design choice: rather than teaching the path walk about a magic "/dev" prefix, devfs is a
 * second filesystem behind the same struct vfs_fs_ops as K36FS, mounted on the directory
 * /dev of the root filesystem. So ls, stat, cd, getdents64 and ".." all work unchanged.
 * The nodes are generated from two tables, never stored:
 *   inode 1                 the directory itself
 *   inode 2 + i             character device dev_chr_table[i] (null, zero, tty, ...)
 *   inode 1000 + i          block device block_get(i) (ahci0, ahci0p1, nvme0n1, ram0, ...)
 * Opening a node is the VFS's job (vfs_open_vnode -> dev_open), devfs only answers lookup,
 * getattr and readdir. Creating, removing or renaming anything here fails with EPERM. */
#include <kernel/block.h>
#include <kernel/dev.h>
#include <kernel/file.h>
#include <kernel/printk.h>
#include <kernel/string.h>
#include <kernel/uapi_io.h>

#define INO_ROOT 1
#define INO_CHR  2
#define INO_BLK  1000

static uint64_t mount_time_ns;

static int nchr(void) {
    int n = 0;
    while (dev_chr_table[n].name) n++;
    return n;
}

static int d_lookup(struct vfs_mount *m, vfs_ino_t dir, const char *name, vfs_ino_t *out) {
    (void)m;
    if (dir != INO_ROOT) return -VFS_ENOTDIR;
    for (int i = 0; dev_chr_table[i].name; i++)
        if (!strcmp(dev_chr_table[i].name, name)) { *out = INO_CHR + (vfs_ino_t)i; return 0; }
    for (int i = 0; i < block_device_count(); i++) {
        struct block_device *d = block_get(i);
        if (d && !strcmp(d->name, name)) { *out = INO_BLK + (vfs_ino_t)i; return 0; }
    }
    if (!strcmp(name, "..") || !strcmp(name, ".")) { *out = INO_ROOT; return 0; }
    return -VFS_ENOENT;
}

static int d_getattr(struct vfs_mount *m, vfs_ino_t ino, struct vfs_stat *st) {
    (void)m;
    memset(st, 0, sizeof *st);
    st->ino = ino;
    st->nlink = 1;
    st->blksize = 4096;
    st->atime_ns = st->mtime_ns = st->ctime_ns = st->crtime_ns = mount_time_ns;
    if (ino == INO_ROOT) {
        st->mode = VFS_S_IFDIR | 0755;
        st->nlink = 2;
        return 0;
    }
    if (ino >= INO_CHR && ino < INO_CHR + (vfs_ino_t)nchr()) {
        const struct chrdev_info *c = &dev_chr_table[ino - INO_CHR];
        st->mode = VFS_S_IFCHR | c->perm;
        st->gid = c->gid;
        st->rdev = c->rdev;
        return 0;
    }
    if (ino >= INO_BLK && block_get((int)(ino - INO_BLK))) {
        st->mode = VFS_S_IFBLK | 0600;     /* root only: raw disk access bypasses every check */
        st->rdev = DEV_MKDEV(DEV_BLOCK_MAJOR, ino - INO_BLK);
        return 0;
    }
    return -VFS_ENOENT;
}

/* Cookie: 0 ".", 1 "..", 2.. the character devices, then the block devices. */
static int d_readdir(struct vfs_mount *m, vfs_ino_t dir, uint64_t *cookie, struct vfs_dirent *out) {
    (void)m;
    if (dir != INO_ROOT) return -VFS_ENOTDIR;
    uint64_t c = *cookie, nc = (uint64_t)nchr();
    if (c < 2) {
        out->ino = INO_ROOT;
        out->type = VFS_S_IFDIR;
        strlcpy(out->name, c ? ".." : ".", sizeof out->name);
    } else if (c < 2 + nc) {
        out->ino = INO_CHR + (c - 2);
        out->type = VFS_S_IFCHR;
        strlcpy(out->name, dev_chr_table[c - 2].name, sizeof out->name);
    } else {
        struct block_device *d = block_get((int)(c - 2 - nc));
        if (!d || c - 2 - nc > 255) return 0;
        out->ino = INO_BLK + (c - 2 - nc);
        out->type = VFS_S_IFBLK;
        strlcpy(out->name, d->name, sizeof out->name);
    }
    *cookie = c + 1;
    return 1;
}

static int d_statfs(struct vfs_mount *m, struct vfs_statfs *out) {
    (void)m;
    memset(out, 0, sizeof *out);
    strlcpy(out->fstype, "devfs", sizeof out->fstype);
    strlcpy(out->device, "devfs", sizeof out->device);
    out->block_size = 4096;
    out->total_inodes = (uint64_t)nchr() + (uint64_t)block_device_count() + 1;
    return 0;
}

static int d_eperm(void) { return -VFS_EPERM; }
static int d_create(struct vfs_mount *m, vfs_ino_t d, const char *n, uint32_t p, vfs_ino_t *o) {
    (void)m; (void)d; (void)n; (void)p; (void)o; return d_eperm();
}
static int d_symlink(struct vfs_mount *m, vfs_ino_t d, const char *n, const char *t) {
    (void)m; (void)d; (void)n; (void)t; return d_eperm();
}
static int d_readlink(struct vfs_mount *m, vfs_ino_t i, char *b, size_t c) {
    (void)m; (void)i; (void)b; (void)c; return -VFS_EINVAL;
}
static int d_link(struct vfs_mount *m, vfs_ino_t d, const char *n, vfs_ino_t t) {
    (void)m; (void)d; (void)n; (void)t; return d_eperm();
}
static int d_unlink(struct vfs_mount *m, vfs_ino_t d, const char *n) {
    (void)m; (void)d; (void)n; return d_eperm();
}
static int d_rename(struct vfs_mount *m, vfs_ino_t od, const char *on, vfs_ino_t nd, const char *nn) {
    (void)m; (void)od; (void)on; (void)nd; (void)nn; return d_eperm();
}
static int64_t d_read(struct vfs_mount *m, vfs_ino_t i, uint64_t o, void *b, size_t l) {
    (void)m; (void)i; (void)o; (void)b; (void)l; return -VFS_EINVAL;
}
static int64_t d_write(struct vfs_mount *m, vfs_ino_t i, uint64_t o, const void *b, size_t l) {
    (void)m; (void)i; (void)o; (void)b; (void)l; return -VFS_EINVAL;
}
static int d_truncate(struct vfs_mount *m, vfs_ino_t i, uint64_t s) {
    (void)m; (void)i; (void)s; return -VFS_EINVAL;
}

static const struct vfs_fs_ops devfs_fs_ops = {
    .name = "devfs",
    .lookup = d_lookup, .getattr = d_getattr, .create = d_create, .mkdir = d_create,
    .symlink = d_symlink, .readlink = d_readlink, .link = d_link, .unlink = d_unlink,
    .rmdir = d_unlink, .rename = d_rename, .read = d_read, .write = d_write,
    .truncate = d_truncate, .readdir = d_readdir, .statfs = d_statfs,
};

const struct vfs_fs_ops *devfs_ops(void) { return &devfs_fs_ops; }

int devfs_mount(void) {
    struct vfs_stat st;
    mount_time_ns = vfs_now_ns();
    int r = vfs_stat("/dev", &st);
    if (r == -VFS_ENOENT) {
        r = vfs_mkdir("/dev", 0755);
        if (r < 0) {
            kprintf("devfs: no /dev directory on the root filesystem and cannot create it: %s\n",
                    vfs_strerror(r));
            return r;
        }
    } else if (r < 0 || !VFS_S_ISDIR(st.mode)) {
        kprintf("devfs: /dev is not a directory; device files unavailable\n");
        return r < 0 ? r : -VFS_ENOTDIR;
    }
    r = vfs_mount_special("/dev", &devfs_fs_ops, "devfs", INO_ROOT);
    if (r < 0) kprintf("devfs: mount on /dev failed: %s\n", vfs_strerror(r));
    else kprintf("devfs: mounted on /dev (%d character devices, %d block devices)\n", nchr(),
                 block_device_count());
    return r;
}
