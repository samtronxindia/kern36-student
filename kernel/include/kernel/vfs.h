/* Virtual filesystem layer. Implemented and extended by I/O (kernel/fs/). Paths, open files,
 * the current directory and mounts live here, on top of the K36FS library (fs/k36fs/).
 *
 * The API is shaped like the POSIX system calls: every function returns 0 (or a non-negative
 * count / file descriptor) on success and a negative VFS_E* errno on failure; vfs_strerror()
 * turns one into text.
 *
 * Milestone 3: descriptors and the cwd belong to the CURRENT I/O CONTEXT (<kernel/file.h>):
 * the calling process's, or a kernel-global one before the scheduler runs and for the kernel
 * shell. The vfs_* functions below are the kernel's convenience API on that context; the
 * system calls (kernel/fs/sys_*.c) use the richer *at() interface of <kernel/file.h>.
 * Locking: none. The kernel is not preempted and the filesystem code never sleeps (disk
 * I/O is polled), so each VFS call runs to completion; see docs/io.md. */
#ifndef KERNEL_VFS_H
#define KERNEL_VFS_H
#include <stddef.h>
#include <stdint.h>

void vfs_init(void);
/* Find a K36FS volume (GPT partition with the K36FS type GUID first, then any block device
 * whose superblock probes OK), mount it at "/", log what happened. 0 ok, <0 if none. */
int vfs_mount_root(void);

/* ---- errors (values match Linux errno numbers, negated on return) ---- */
enum {
    VFS_EPERM = 1, VFS_ENOENT = 2, VFS_EIO = 5, VFS_ENXIO = 6, VFS_E2BIG = 7, VFS_EBADF = 9,
    VFS_ENOMEM = 12, VFS_EACCES = 13, VFS_EBUSY = 16, VFS_EEXIST = 17, VFS_EXDEV = 18,
    VFS_ENODEV = 19, VFS_ENOTDIR = 20, VFS_EISDIR = 21, VFS_EINVAL = 22, VFS_ENFILE = 23,
    VFS_EMFILE = 24, VFS_EFBIG = 27, VFS_ENOSPC = 28, VFS_ESPIPE = 29, VFS_EROFS = 30,
    VFS_EMLINK = 31, VFS_ERANGE = 34, VFS_ENAMETOOLONG = 36, VFS_ENOSYS = 38,
    VFS_ENOTEMPTY = 39, VFS_ELOOP = 40, VFS_EINTR = 4, VFS_EAGAIN = 11, VFS_EFAULT = 14,
    VFS_ENOTTY = 25, VFS_EPIPE = 32, VFS_ENODATA = 61, VFS_EOVERFLOW = 75,
};
const char *vfs_strerror(int err); /* accepts err or -err */

/* ---- limits ---- */
#define VFS_PATH_MAX    1024   /* including the NUL, like Linux PATH_MAX (4096 there) */
#define VFS_NAME_MAX    255    /* = KFS_NAME_MAX */
#define VFS_SYMLOOP_MAX 40     /* symlinks followed during one path resolution */
/* Descriptors per process (tables grow on demand up to this; = RLIMIT_NOFILE). Open file
 * descriptions system-wide: FILE_MAX in <kernel/file.h>. */
#define VFS_FD_MAX      1024
#define VFS_MAX_MOUNTS  8

/* ---- open flags (Linux values) ---- */
#define VFS_O_RDONLY    0x0000
#define VFS_O_WRONLY    0x0001
#define VFS_O_RDWR      0x0002
#define VFS_O_ACCMODE   0x0003
#define VFS_O_CREAT     0x0040
#define VFS_O_EXCL      0x0080
#define VFS_O_TRUNC     0x0200
#define VFS_O_APPEND    0x0400
#define VFS_O_NONBLOCK  0x0800
#define VFS_O_DIRECTORY 0x10000
#define VFS_O_NOFOLLOW  0x20000
#define VFS_O_CLOEXEC   0x80000

#define VFS_SEEK_SET 0
#define VFS_SEEK_CUR 1
#define VFS_SEEK_END 2

/* ---- file types / permissions (POSIX values) ---- */
#define VFS_S_IFMT  0170000u
#define VFS_S_IFREG 0100000u
#define VFS_S_IFDIR 0040000u
#define VFS_S_IFLNK 0120000u
#define VFS_S_IFCHR 0020000u
#define VFS_S_IFBLK 0060000u
#define VFS_S_IFIFO 0010000u
#define VFS_S_ISREG(m) (((m) & VFS_S_IFMT) == VFS_S_IFREG)
#define VFS_S_ISDIR(m) (((m) & VFS_S_IFMT) == VFS_S_IFDIR)
#define VFS_S_ISLNK(m) (((m) & VFS_S_IFMT) == VFS_S_IFLNK)
#define VFS_S_ISCHR(m) (((m) & VFS_S_IFMT) == VFS_S_IFCHR)
#define VFS_S_ISBLK(m) (((m) & VFS_S_IFMT) == VFS_S_IFBLK)

typedef uint64_t vfs_ino_t;

struct vfs_stat {
    uint32_t dev;            /* mount table index */
    vfs_ino_t ino;
    uint32_t mode, nlink, uid, gid;
    uint64_t size;           /* bytes */
    uint64_t blocks;         /* allocated, in units of blksize */
    uint32_t blksize;
    uint64_t atime_ns, mtime_ns, ctime_ns, crtime_ns; /* ns since the Unix epoch */
    uint32_t rdev;           /* device nodes: DEV_MKDEV(major, minor), see <kernel/file.h> */
};

struct vfs_statfs {
    char fstype[16];         /* "k36fs" */
    char device[16];         /* block device name */
    char label[32];
    uint32_t block_size;
    uint64_t total_blocks, free_blocks, total_inodes, free_inodes;
    uint32_t journal_blocks;
    uint64_t journal_replayed;
    int read_only;
};

struct vfs_dirent {
    vfs_ino_t ino;
    uint32_t type;           /* VFS_S_IF* bits of the entry */
    char name[VFS_NAME_MAX + 1];
};

/* ---- mounts ----
 * A mounted filesystem is driven entirely through an ops table working on inode numbers, so a
 * second filesystem type only needs another table: devfs (kernel/dev/devfs.c) is mounted on
 * /dev this way. A mount other than the root covers a directory of its parent mount; the path
 * walk switches to the mount's root when it reaches the covered directory, and ".." at the
 * mount's root goes back to the covered directory. Optional ops may be NULL. */
struct vfs_mount;
struct vfs_fs_ops {
    const char *name;
    int (*lookup)(struct vfs_mount *m, vfs_ino_t dir, const char *name, vfs_ino_t *out);
    int (*getattr)(struct vfs_mount *m, vfs_ino_t ino, struct vfs_stat *out);
    int (*create)(struct vfs_mount *m, vfs_ino_t dir, const char *name, uint32_t perm, vfs_ino_t *out);
    int (*mkdir)(struct vfs_mount *m, vfs_ino_t dir, const char *name, uint32_t perm, vfs_ino_t *out);
    int (*symlink)(struct vfs_mount *m, vfs_ino_t dir, const char *name, const char *target);
    int (*readlink)(struct vfs_mount *m, vfs_ino_t ino, char *buf, size_t cap);
    int (*link)(struct vfs_mount *m, vfs_ino_t dir, const char *name, vfs_ino_t target);
    int (*unlink)(struct vfs_mount *m, vfs_ino_t dir, const char *name);
    int (*rmdir)(struct vfs_mount *m, vfs_ino_t dir, const char *name);
    int (*rename)(struct vfs_mount *m, vfs_ino_t odir, const char *oname, vfs_ino_t ndir, const char *nname);
    int64_t (*read)(struct vfs_mount *m, vfs_ino_t ino, uint64_t off, void *buf, size_t len);
    int64_t (*write)(struct vfs_mount *m, vfs_ino_t ino, uint64_t off, const void *buf, size_t len);
    int (*truncate)(struct vfs_mount *m, vfs_ino_t ino, uint64_t size);
    int (*readdir)(struct vfs_mount *m, vfs_ino_t dir, uint64_t *cookie, struct vfs_dirent *out);
    int (*sync)(struct vfs_mount *m);
    int (*statfs)(struct vfs_mount *m, struct vfs_statfs *out);
    int (*unmount)(struct vfs_mount *m);
    /* Optional: pin an inode while it is open or someone's cwd (unlink-while-open). */
    int (*hold)(struct vfs_mount *m, vfs_ino_t ino);
    int (*release)(struct vfs_mount *m, vfs_ino_t ino);
    int (*chmod)(struct vfs_mount *m, vfs_ino_t ino, uint32_t perm);
    /* Milestone 4 (optional; NULL: the filesystem has no owners to change -> EPERM).
     * set_creds: owner of inodes made by the next create/mkdir/symlink calls.
     * chown: (vfs_ino_t)-1 style "keep" is (uint32_t)-1. utimens: VFS_TIME_KEEP = keep. */
    void (*set_creds)(struct vfs_mount *m, uint32_t uid, uint32_t gid);
    int (*chown)(struct vfs_mount *m, vfs_ino_t ino, uint32_t uid, uint32_t gid);
    int (*utimens)(struct vfs_mount *m, vfs_ino_t ino, uint64_t atime_ns, uint64_t mtime_ns);
};
#define VFS_TIME_KEEP 0xFFFFFFFFFFFFFFFFull

struct block_device;
struct vfs_mount {
    int used;
    char path[64];                 /* "/", "/dev" */
    char fstype[16];
    const struct vfs_fs_ops *ops;
    void *fs;                      /* filesystem private (struct kfs_fs *) */
    void *priv;                    /* glue private (block adapter) */
    struct block_device *dev;
    vfs_ino_t root;
    int read_only;
    struct vfs_mount *parent;      /* NULL for the root mount */
    vfs_ino_t covered;             /* directory of parent that this mount hides */
    int refs;                      /* open files + working directories inside this mount */
};

/* Mount the K36FS volume on block device `devname` at directory `path` ("/" first; then any
 * directory). Mounting "/" also mounts devfs on /dev. */
int vfs_mount(const char *devname, const char *path, unsigned flags);
/* Milestone 5 (packages): the same with a filesystem type: NULL or "k36fs", or "vfat"
 * (also "fat", "msdos": the FAT32 driver in kernel/fs/fat/, used for /boot). */
int vfs_mount_type(const char *devname, const char *path, unsigned flags, const char *fstype);
int vfs_umount(const char *path);   /* "/" also detaches /dev; EBUSY while files are open */
/* Iterate mounts: returns NULL past the end. */
const struct vfs_mount *vfs_get_mount(int index);
/* The mount whose device is dev or a partition of dev / the parent of dev; NULL if none. */
const struct vfs_mount *vfs_mount_of_device(const struct block_device *dev);
int vfs_root_mounted(void);

/* ---- files ----
 * Descriptors index the current context's table (see the top of this file). */
int vfs_open(const char *path, int flags, uint32_t perm);
int vfs_close(int fd);
int64_t vfs_read(int fd, void *buf, size_t len);
int64_t vfs_write(int fd, const void *buf, size_t len);
int64_t vfs_pread(int fd, void *buf, size_t len, uint64_t off);
int64_t vfs_lseek(int fd, int64_t off, int whence);
int vfs_fstat(int fd, struct vfs_stat *st);
int vfs_ftruncate(int fd, uint64_t size);
int vfs_dup(int fd);
int vfs_open_count(void);          /* open file descriptions system-wide (leak checks) */
int vfs_chmod(const char *path, uint32_t perm);

int vfs_stat(const char *path, struct vfs_stat *st);
int vfs_lstat(const char *path, struct vfs_stat *st);
int vfs_truncate(const char *path, uint64_t size);
int vfs_mkdir(const char *path, uint32_t perm);
int vfs_rmdir(const char *path);
int vfs_unlink(const char *path);
int vfs_rename(const char *oldpath, const char *newpath);
int vfs_link(const char *oldpath, const char *newpath);
int vfs_symlink(const char *target, const char *linkpath);
int vfs_readlink(const char *path, char *buf, size_t cap); /* returns length, not terminated past cap */

/* Directories: opendir returns a descriptor; readdir returns 1 with an entry, 0 at the end. */
int vfs_opendir(const char *path);
int vfs_readdir(int fd, struct vfs_dirent *out);
int vfs_closedir(int fd);

int vfs_chdir(const char *path);
int vfs_getcwd(char *buf, size_t cap); /* returns length */
int vfs_sync(void);
int vfs_statfs(const char *path, struct vfs_statfs *out);

/* 1 if directory `dir_path` is `path` or one of its ancestors (walks ".." by inode, so it
 * sees through symlinks); 0 if not; <0 on error. Used by cp -r / mv to refuse copying or
 * moving a directory into itself. */
int vfs_is_ancestor(const char *dir_path, const char *path);

/* Glue-internal registration of filesystem types (kernel/fs/k36fs_glue.c). */
struct vfs_fstype {
    const char *name;
    int (*probe)(struct block_device *dev);                       /* 0 if recognised */
    int (*mount)(struct block_device *dev, unsigned flags, struct vfs_mount *m);
};
#define VFS_MOUNT_RDONLY 1u
const struct vfs_fstype *vfs_k36fs_type(void);
const struct vfs_fstype *vfs_fat_type(void);        /* kernel/fs/fat/fat_vfs.c (milestone 5) */
/* Format `dev` with K36FS. */
int vfs_mkfs(struct block_device *dev, const char *label);
/* Classify a block device for lsblk: "k36fs", "fat", "gpt", "efi-system", "" ... */
const char *vfs_probe_type(struct block_device *dev);
/* Realtime clock: ns since the Unix epoch (CMOS RTC at first use + monotonic timer). */
uint64_t vfs_now_ns(void);
/* Set the realtime clock. Only for set_realtime (kernel/syscall/sys_time.c), which also wakes
 * the absolute sleepers; settimeofday and clock_settime check the privilege. */
void vfs_set_now_ns(uint64_t ns);
#endif
