/* Open file descriptions (struct file) and the file operations of regular files,
 * directories and O_PATH descriptors.
 *
 * A description is created by open()/pipe()/..., referenced by every descriptor that
 * dup() or fork() made from it (they share the offset and the status flags), and by each
 * system call while it runs. The last file_put() calls ops->release and unpins the vnode,
 * which for an unlinked file is what finally frees its inode. */
#include <kernel/file.h>
#include <kernel/perm.h>
#include <kernel/proc.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/string.h>
#include <kernel/uaccess.h>
#include <kernel/uapi_io.h>

static int nfiles;

int file_count(void) { return nfiles; }

struct file *file_alloc(const struct file_ops *ops, int flags) {
    if (nfiles >= FILE_MAX) return 0;
    struct file *f = kzalloc(sizeof *f);
    if (!f) return 0;
    f->refs = 1;
    f->ops = ops;
    f->flags = flags;
    nfiles++;
    return f;
}

void file_put(struct file *f) {
    if (!f) return;
    if (f->refs <= 0) {
        kprintf("file: put of a free description %p\n", (void *)f);
        return;
    }
    if (--f->refs > 0) return;
    if (f->ops && f->ops->release) f->ops->release(f);
    if (f->vn.m) vn_release(f->vn);
    nfiles--;
    kfree(f);
}

/* ---- io_buf --------------------------------------------------------------------- */

int iobuf_put(struct io_buf *b, const void *src, size_t n) {
    if (n > iobuf_left(b)) n = iobuf_left(b);
    if (b->user) {
        if (copy_to_user(b->base + b->done, src, n) < 0) return -VFS_EFAULT;
    } else {
        memcpy(b->base + b->done, src, n);
    }
    b->done += n;
    return 0;
}

int iobuf_get(struct io_buf *b, void *dst, size_t n) {
    if (n > iobuf_left(b)) n = iobuf_left(b);
    if (b->user) {
        if (copy_from_user(dst, b->base + b->done, n) < 0) return -VFS_EFAULT;
    } else {
        memcpy(dst, b->base + b->done, n);
    }
    b->done += n;
    return 0;
}

/* ---- generic entry points ------------------------------------------------------- */

int64_t file_read_at(struct file *f, struct io_buf *b, uint64_t *off) {
    if (!file_readable(f)) return -VFS_EBADF;
    if (!f->ops->read) return -VFS_EINVAL;
    if (!b->len) return 0;
    return f->ops->read(f, b, off ? off : &f->off);
}

int64_t file_write_at(struct file *f, struct io_buf *b, uint64_t *off) {
    if (!file_writable(f)) return -VFS_EBADF;
    if (!f->ops->write) return -VFS_EINVAL;
    if (!b->len) return 0;
    uint64_t pos;
    if (!off) {
        off = &f->off;
    } else {
        pos = *off;        /* pwrite: Linux ignores O_APPEND's effect on the shared offset */
        off = &pos;
    }
    return f->ops->write(f, b, off);
}

int file_stat(struct file *f, struct vfs_stat *st) {
    memset(st, 0, sizeof *st);
    if (f->vn.m) return vn_getattr(f->vn, st);
    if (f->ops->stat) return f->ops->stat(f, st);
    return -VFS_EBADF;
}

/* ---- regular files ---------------------------------------------------------------
 * Data moves in chunks of at most RW_CHUNK through a kernel bounce buffer: the filesystem
 * works on kernel memory, and user memory is touched only by copy_to_user/copy_from_user. */
#define RW_CHUNK (64u * 1024)

static int64_t reg_read(struct file *f, struct io_buf *b, uint64_t *off) {
    struct vfs_mount *m = f->vn.m;
    size_t bsz = iobuf_left(b) < RW_CHUNK ? iobuf_left(b) : RW_CHUNK;
    char *bounce = kmalloc(bsz);
    if (!bounce) return -VFS_ENOMEM;
    int64_t total = 0, r = 0;
    while (iobuf_left(b)) {
        if (*off >= (uint64_t)INT64_MAX) break;
        size_t want = iobuf_left(b) < bsz ? iobuf_left(b) : bsz;
        int64_t n = m->ops->read(m, f->vn.ino, *off, bounce, want);
        if (n < 0) { r = n; break; }
        if (n == 0) break;
        if (iobuf_put(b, bounce, (size_t)n) < 0) { r = -VFS_EFAULT; break; }
        *off += (uint64_t)n;
        total += n;
        if ((size_t)n < want) break;   /* end of file */
    }
    kfree(bounce);
    return total ? total : r;
}

static int64_t reg_write(struct file *f, struct io_buf *b, uint64_t *off) {
    struct vfs_mount *m = f->vn.m;
    if (m->read_only) return -VFS_EROFS;
    if (off == &f->off && (f->flags & K_O_APPEND)) {
        struct vfs_stat st;
        int r = vn_getattr(f->vn, &st);
        if (r < 0) return r;
        *off = st.size;
    }
    if (*off >= (uint64_t)INT64_MAX) return -VFS_EFBIG;
    if (cred_current()->euid != 0 && m->ops->chmod) {
        /* Milestone 4: a non-root write to a set-user/group-ID executable clears those bits
         * (Linux file_remove_privs), so a writable set-ID program cannot become a trojan. */
        struct vfs_stat st;
        int r = vn_getattr(f->vn, &st);
        if (r < 0) return r;
        uint32_t kill = perm_write_kill_bits(&st);
        if (kill && (r = m->ops->chmod(m, f->vn.ino, st.mode & 07777 & ~kill)) < 0) return r;
    }
    size_t bsz = iobuf_left(b) < RW_CHUNK ? iobuf_left(b) : RW_CHUNK;
    char *bounce = kmalloc(bsz);
    if (!bounce) return -VFS_ENOMEM;
    int64_t total = 0, r = 0;
    while (iobuf_left(b)) {
        size_t want = iobuf_left(b) < bsz ? iobuf_left(b) : bsz;
        if (want > (uint64_t)INT64_MAX - *off) want = (size_t)((uint64_t)INT64_MAX - *off);
        if (!want) { r = -VFS_EFBIG; break; }
        if (iobuf_get(b, bounce, want) < 0) { r = -VFS_EFAULT; break; }
        int64_t n = m->ops->write(m, f->vn.ino, *off, bounce, want);
        if (n < 0) { r = n; break; }
        *off += (uint64_t)n;
        total += n;
        if ((size_t)n < want) break;
    }
    kfree(bounce);
    return total ? total : r;
}

static int64_t reg_lseek(struct file *f, int64_t off, int whence) {
    int64_t base;
    struct vfs_stat st;
    int r;
    switch (whence) {
    case 0: base = 0; break;                                   /* SEEK_SET */
    case 1: base = (int64_t)f->off; break;                     /* SEEK_CUR */
    case 2: case 3: case 4:                                    /* SEEK_END, SEEK_DATA, SEEK_HOLE */
        if ((r = vn_getattr(f->vn, &st)) < 0) return r;
        if (whence == 2) { base = (int64_t)st.size; break; }
        /* No hole map from the library: all data, one hole at the end of the file. */
        if (off < 0 || (uint64_t)off >= st.size) return -VFS_ENXIO;
        f->off = whence == 3 ? (uint64_t)off : st.size;
        return (int64_t)f->off;
    default: return -VFS_EINVAL;
    }
    if ((off > 0 && base > INT64_MAX - off) || base + off < 0) return -VFS_EINVAL;
    f->off = (uint64_t)(base + off);
    return (int64_t)f->off;
}

static int reg_truncate(struct file *f, uint64_t size) {
    if (size > (uint64_t)INT64_MAX) return -VFS_EINVAL;
    return vfs_truncate_vnode(f->vn, size);
}

const struct file_ops vfs_reg_fops = {
    .name = "file",
    .read = reg_read,
    .write = reg_write,
    .lseek = reg_lseek,
    .truncate = reg_truncate,
};

/* ---- directories -----------------------------------------------------------------
 * The offset is the filesystem's readdir cookie: 0 = start. lseek(fd, 0, SEEK_SET) is
 * rewinddir; seekdir() passes back a d_off value from getdents64. */
static int64_t dir_read(struct file *f, struct io_buf *b, uint64_t *off) {
    (void)f; (void)b; (void)off;
    return -VFS_EISDIR;
}

static int64_t dir_lseek(struct file *f, int64_t off, int whence) {
    if (whence == 0 && off >= 0) { f->off = (uint64_t)off; return off; }
    if (whence == 1 && off == 0) return (int64_t)f->off;
    return -VFS_EINVAL;
}

static int dir_readdir(struct file *f, struct vfs_dirent *out) {
    struct vfs_mount *m = f->vn.m;
    return m->ops->readdir(m, f->vn.ino, &f->off, out);
}

const struct file_ops vfs_dir_fops = {
    .name = "directory",
    .read = dir_read,
    .lseek = dir_lseek,
    .readdir = dir_readdir,
};

/* O_PATH: a handle on a name, usable only for fstat, fchdir and as an *at() dirfd. */
const struct file_ops vfs_path_fops = { .name = "path" };
