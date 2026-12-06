/* Open file descriptions, file operations, descriptor tables and the per-process I/O context.
 * Owned by I/O (kernel/fs/, kernel/ipc/, kernel/tty/, kernel/dev/). Internal to the kernel:
 * the process core sees only the io_proc_* hooks of <kernel/fdtable.h>.
 *
 * Three layers (see docs/io.md for the picture):
 *
 *   descriptor (small int, per process)  ->  struct file (open file description: offset,
 *   flags, ops; shared by dup() and fork())  ->  object (vnode = mount + inode, pipe, tty,
 *   device)
 *
 * Every kind of open object provides a struct file_ops; the system calls only ever talk to
 * that table, so regular files, directories, pipes, terminals and device nodes look alike. */
#ifndef KERNEL_FILE_H
#define KERNEL_FILE_H
#include <stddef.h>
#include <stdint.h>
#include <kernel/vfs.h>

/* ---- a buffer that is either in user space or in the kernel ----------------------------
 * read/write implementations copy through these helpers, so the same code serves system
 * calls (user buffers: copy_to_user/copy_from_user, which may fail with -EFAULT) and kernel
 * callers (kernel shell, kfile_*: plain memcpy). `done` counts the bytes moved so far. */
struct io_buf {
    char *base;
    size_t len;
    size_t done;
    int user;
};
static inline size_t iobuf_left(const struct io_buf *b) { return b->len - b->done; }
/* Read direction: copy n bytes from kernel memory src into the buffer. 0 or -EFAULT. */
int iobuf_put(struct io_buf *b, const void *src, size_t n);
/* Write direction: take n bytes out of the buffer into kernel memory dst. 0 or -EFAULT. */
int iobuf_get(struct io_buf *b, void *dst, size_t n);

/* ---- vnodes -------------------------------------------------------------------------- */
struct vnode { struct vfs_mount *m; vfs_ino_t ino; };

/* ---- open file descriptions ---------------------------------------------------------- */
struct file;
struct file_ops {
    const char *name;
    /* Transfer bytes between the object and b; *off is the file position to use and
     * advance (the caller passes &f->off, or a private copy for pread/pwrite). Return the
     * byte count (may be short), or -errno if nothing was transferred. Stream objects
     * (pipes, ttys) may block; they ignore *off. NULL: -EINVAL. */
    int64_t (*read)(struct file *f, struct io_buf *b, uint64_t *off);
    int64_t (*write)(struct file *f, struct io_buf *b, uint64_t *off);
    /* NULL: -ESPIPE. Returns the new offset. */
    int64_t (*lseek)(struct file *f, int64_t off, int whence);
    /* arg is a user pointer for most commands. NULL: -ENOTTY. */
    int (*ioctl)(struct file *f, unsigned long cmd, unsigned long arg);
    int (*stat)(struct file *f, struct vfs_stat *st);
    /* Return the K_POLL* events that are ready now (never blocks). NULL: always readable
     * and writable (regular files). Objects whose readiness changes call io_poll_wake(). */
    int (*poll)(struct file *f);
    /* Directories: next entry, 1 / 0 at the end / -errno; uses f->off as the cookie. */
    int (*readdir)(struct file *f, struct vfs_dirent *out);
    int (*truncate)(struct file *f, uint64_t size);
    /* Last reference dropped: free the object's resources. */
    void (*release)(struct file *f);
};

struct file {
    int refs;                   /* descriptors + in-flight system calls holding it */
    int flags;                  /* K_O_ACCMODE bits, K_O_APPEND, K_O_NONBLOCK, K_O_PATH... */
    uint64_t off;               /* file position (readdir cookie for directories) */
    const struct file_ops *ops;
    struct vnode vn;            /* where it was opened from; vn.m == NULL for pipes */
    uint32_t rdev;              /* device number for device nodes */
    void *priv;                 /* pipe end, tty, block device... */
};

/* Allocate a description with refs = 1 (NULL: -ENFILE / out of memory). */
struct file *file_alloc(const struct file_ops *ops, int flags);
static inline struct file *file_get(struct file *f) { f->refs++; return f; }
void file_put(struct file *f);            /* drop a reference; the last one releases */
int file_count(void);                     /* live descriptions (leak checks) */
#define FILE_MAX 8192                     /* system-wide limit on open descriptions (ENFILE) */

/* read/write through the description with the usual checks (EBADF for the wrong access
 * mode or O_PATH). off == NULL: use and advance f->off (O_APPEND honoured); otherwise
 * pread/pwrite at *off. */
int64_t file_read_at(struct file *f, struct io_buf *b, uint64_t *off);
int64_t file_write_at(struct file *f, struct io_buf *b, uint64_t *off);
int file_stat(struct file *f, struct vfs_stat *st);

static inline int file_readable(const struct file *f) {
    return (f->flags & 3) != 1 && !(f->flags & 010000000);   /* not O_WRONLY, not O_PATH */
}
static inline int file_writable(const struct file *f) {
    return (f->flags & 3) != 0 && !(f->flags & 010000000);
}

/* ---- per-process I/O context ---------------------------------------------------------- */
#define FD_LIMIT VFS_FD_MAX      /* descriptors per process (1024, Linux's default RLIMIT_NOFILE) */
struct fd_entry { struct file *file; uint8_t cloexec; };
struct fdtable { int cap; struct fd_entry *fds; };

struct tty;
struct io_ctx {
    struct fdtable fdt;
    struct vnode cwd;           /* cwd.m == NULL means "the root directory" (pins nothing) */
    uint32_t umask;
    struct tty *ctty;           /* controlling terminal (tty1..tty4), NULL if none */
    char *cwd_cache;            /* getcwd() result, valid while cwd_gen == vfs_ns_gen */
    uint64_t cwd_gen;
    int users;                  /* processes/threads sharing it: the threads of one process
                                 * (clone with CLONE_FILES|CLONE_FS, io_proc_share) */
};
/* The context of the running process, or the kernel-global context (kernel shell, boot,
 * processes the process core created without I/O state). Never NULL. */
struct io_ctx *io_ctx_current(void);
struct io_ctx *io_ctx_kernel(void);

/* Descriptor table operations on the current context. */
struct file *fd_get(int fd);              /* takes a reference: release with file_put */
int fd_install(struct file *f, int cloexec); /* lowest free fd >= 0; consumes the reference */
int fd_install_min(struct file *f, int minfd, int cloexec);
int fd_close(int fd);
int fd_dup2(int oldfd, int newfd, int cloexec); /* dup3 semantics (no oldfd==newfd check) */
int fd_get_cloexec(int fd);
int fd_set_cloexec(int fd, int on);

/* ---- poll support ----------------------------------------------------------------------
 * One wait queue for everybody in poll(): a process may sleep on only one wait queue at a
 * time, so poll() cannot sleep on every file's queue. Any object whose readiness changes
 * calls io_poll_wake(); pollers wake, re-check all their descriptors, and sleep again.
 * Safe from interrupt context. */
void io_poll_wake(void);
struct wait_queue *io_poll_queue(void);

/* ---- VFS internals used by the system call layer (kernel/fs/vfs.c) ---------------------- */
/* Bumped on every namespace change (create/remove/rename/mount): invalidates getcwd caches. */
extern uint64_t vfs_ns_gen;
/* Resolve `path` relative to directory `start` (start.m == NULL: the current context's cwd).
 * follow: follow a final symlink. Fills *out and, if st != NULL, its attributes. */
int vfs_resolve_at(struct vnode start, const char *path, int follow, struct vnode *out,
                   struct vfs_stat *st);
int vn_getattr(struct vnode v, struct vfs_stat *st);
int vn_hold(struct vnode v);              /* pin inode (unlink-while-open) and mount; 0 or -errno */
void vn_release(struct vnode v);
/* The start directory for an *at() call: AT_FDCWD -> cwd, else the directory open on dirfd
 * (-EBADF / -ENOTDIR). The result is not held: it is only valid during the system call. */
int vfs_dirfd_vnode(int dirfd, struct vnode *out);

/* Open with full Linux semantics; returns a new description (not yet in a table). */
int vfs_open_file(struct vnode start, const char *path, int flags, uint32_t mode,
                  struct file **out);
/* Open an already resolved vnode (O_PATH, AT_EMPTY_PATH, devfs) */
int vfs_open_vnode(struct vnode v, const struct vfs_stat *st, int flags, struct file **out);

/* *at() versions of the path operations; start.m == NULL: cwd. */
int vfs_mkdir_at(struct vnode start, const char *path, uint32_t perm);
int vfs_rmdir_at(struct vnode start, const char *path);
int vfs_unlink_at(struct vnode start, const char *path);
int vfs_rename_at(struct vnode ostart, const char *oldpath, struct vnode nstart, const char *newpath);
int vfs_link_at(struct vnode ostart, const char *oldpath, struct vnode nstart, const char *newpath,
                int follow);
int vfs_symlink_at(const char *target, struct vnode start, const char *linkpath);
int vfs_readlink_at(struct vnode start, const char *path, char *buf, size_t cap);
int vfs_chdir_vnode(struct vnode v);
int vfs_chmod_vnode(struct vnode v, uint32_t perm);
/* Milestone 4: ownership and times, with the permission rules of <kernel/perm.h>.
 * uid/gid (uint32_t)-1 = unchanged. utimens: VFS_TIME_KEEP = unchanged; explicit = 1 when
 * the caller gave explicit times (owner/root only), 0 for "now" (owner, root, or anyone
 * with write permission). */
int vfs_chown_vnode(struct vnode v, uint32_t uid, uint32_t gid);
int vfs_utimens_vnode(struct vnode v, uint64_t atime_ns, uint64_t mtime_ns, int explicit_times);
/* Internal open flag (not a Linux flag; stripped from user requests): open for the ELF
 * loader without the read-permission check - execve checks MAY_EXEC itself. */
#define VFS_O_KEXEC 0x40000000
int vfs_truncate_vnode(struct vnode v, uint64_t size);
int vfs_statfs_vnode(struct vnode v, struct vfs_statfs *out);
int vfs_is_mountpoint(struct vnode v);
/* Mount a filesystem that has no block device (devfs) on directory `path`. */
int vfs_mount_special(const char *path, const struct vfs_fs_ops *ops, const char *fstype,
                      vfs_ino_t root);

/* Generic file operations of regular files and directories (kernel/fs/file.c). */
extern const struct file_ops vfs_reg_fops, vfs_dir_fops, vfs_path_fops;

/* k36_kinfo(K36_KINFO_MEMMAP) needs the boot memory map: whoever has the boot_info
 * pointer passes it here (the kernel shell does; see docs/io.md). */
struct boot_info;
void io_set_boot_info(const struct boot_info *bi);

/* ---- devices (kernel/dev/) ------------------------------------------------------------ */
#define DEV_MKDEV(ma, mi) (((uint32_t)(ma) << 8) | (uint32_t)(mi))
#define DEV_MAJOR(d) ((d) >> 8)
#define DEV_MINOR(d) ((d) & 0xff)
/* Linux encoding of a dev_t for st_dev / st_rdev. */
static inline uint64_t dev_encode_linux(uint32_t d) {
    uint64_t ma = DEV_MAJOR(d), mi = DEV_MINOR(d);
    return (mi & 0xff) | ((ma & 0xfff) << 8) | ((mi & ~0xffull) << 12) | ((ma & ~0xfffull) << 32);
}
/* Set up f (ops, priv) for the character (is_blk = 0) or block device rdev. */
int dev_open(uint32_t rdev, int is_blk, struct file *f);
/* Mount the device filesystem at /dev (called after the root mount). */
int devfs_mount(void);
const struct vfs_fs_ops *devfs_ops(void);
#endif
