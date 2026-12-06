/* K36FS - public API of the filesystem library.
 *
 * The library is portable C with no kernel dependencies: the same sources are compiled into
 * the kernel and into the host tools (mkfs.k36fs, fsck.k36fs, the crash-test harness).
 * Everything it needs from its environment comes through struct kfs_blockdev and kfs_port.h.
 * It works on inode numbers; path walking, open files and the current directory belong to the
 * VFS layer above it. Not thread-safe: callers serialise access to one kfs_fs.
 *
 * All functions return 0 or a positive count on success and a negative KFS_E* on error.
 * Every operation that changes metadata is one atomic journal transaction: after a crash at
 * any point, mounting replays the journal and the operation is either fully there or absent.
 * This API is FROZEN for milestone 2; additions are allowed, signature changes are not. */
#ifndef K36FS_H
#define K36FS_H
#include <stddef.h>
#include <stdint.h>

#define KFS_BLOCK_SIZE 4096u
#define KFS_NAME_MAX   255
#define KFS_ROOT_INO   1ull

enum {
    KFS_EIO = -5, KFS_ENOMEM = -12, KFS_EEXIST = -17, KFS_ENOTDIR = -20, KFS_EISDIR = -21,
    KFS_EINVAL = -22, KFS_EFBIG = -27, KFS_ENOSPC = -28, KFS_EROFS = -30, KFS_EMLINK = -31,
    KFS_ENAMETOOLONG = -36, KFS_ENOTEMPTY = -39, KFS_ENOENT = -2,
    KFS_ECORRUPT = -117, /* checksum or structure validation failed */
    KFS_EBADFS = -118,   /* not a K36FS volume or unsupported version/features */
};

/* File types live in the top bits of mode, POSIX style. */
#define KFS_S_IFMT  0170000u
#define KFS_S_IFREG 0100000u
#define KFS_S_IFDIR 0040000u
#define KFS_S_IFLNK 0120000u

typedef uint64_t kfs_ino_t;
struct kfs_fs; /* opaque mounted filesystem */

/* The block device underneath, in units of KFS_BLOCK_SIZE. write() may be cached by the
 * device; only flush() guarantees durability. The journal relies on flush as a barrier. */
struct kfs_blockdev {
    void *ctx;
    uint64_t block_count;
    int (*read)(void *ctx, uint64_t block, uint32_t count, void *buf);
    int (*write)(void *ctx, uint64_t block, uint32_t count, const void *buf);
    int (*flush)(void *ctx);
};

struct kfs_format_opts {
    const char *label;        /* up to 31 chars, may be NULL */
    uint32_t journal_blocks;  /* 0 = choose from volume size */
    uint64_t inode_count;     /* 0 = choose from volume size (ignored if inodes are dynamic) */
    const uint8_t *uuid;      /* 16 bytes, NULL = caller has none (library derives one) */
    uint64_t now_ns;          /* creation time, ns since the Unix epoch */
};

struct kfs_stat {
    kfs_ino_t ino;
    uint32_t mode, nlink, uid, gid;
    uint64_t size;            /* bytes */
    uint64_t blocks;          /* KFS_BLOCK_SIZE blocks allocated */
    uint64_t atime_ns, mtime_ns, ctime_ns, crtime_ns;
};

struct kfs_statfs {
    uint64_t total_blocks, free_blocks, total_inodes, free_inodes;
    uint32_t journal_blocks;
    uint64_t journal_replayed_txns; /* transactions replayed by this mount */
    char label[32];
    uint8_t uuid[16];
    uint32_t version;
};

struct kfs_dirent {
    kfs_ino_t ino;
    uint32_t mode;            /* type bits at least */
    uint16_t name_len;
    char name[KFS_NAME_MAX + 1];
};

#define KFS_MOUNT_RDONLY 1u   /* replay is still done in memory if the journal is dirty */

int kfs_format(struct kfs_blockdev *dev, const struct kfs_format_opts *opts);
int kfs_probe(struct kfs_blockdev *dev);                 /* 0 if a K36FS superblock is present */
int kfs_probe_label(struct kfs_blockdev *dev, char label[33]); /* the same, and its label */
int kfs_mount(struct kfs_blockdev *dev, unsigned flags, struct kfs_fs **out); /* replays journal */
int kfs_unmount(struct kfs_fs *fs);                       /* sync, checkpoint, mark clean, free */
int kfs_sync(struct kfs_fs *fs);                          /* commit + flush everything */
int kfs_statfs(struct kfs_fs *fs, struct kfs_statfs *out);
/* Clock used for timestamps; default returns 0. */
void kfs_set_clock(struct kfs_fs *fs, uint64_t (*now_ns)(void));

int kfs_lookup(struct kfs_fs *fs, kfs_ino_t dir, const char *name, kfs_ino_t *out);
int kfs_stat(struct kfs_fs *fs, kfs_ino_t ino, struct kfs_stat *out);
int kfs_create(struct kfs_fs *fs, kfs_ino_t dir, const char *name, uint32_t perm, kfs_ino_t *out);
int kfs_mkdir(struct kfs_fs *fs, kfs_ino_t dir, const char *name, uint32_t perm, kfs_ino_t *out);
int kfs_symlink(struct kfs_fs *fs, kfs_ino_t dir, const char *name, const char *target, kfs_ino_t *out);
int kfs_readlink(struct kfs_fs *fs, kfs_ino_t ino, char *buf, size_t cap); /* returns length */
int kfs_link(struct kfs_fs *fs, kfs_ino_t dir, const char *name, kfs_ino_t target);
int kfs_unlink(struct kfs_fs *fs, kfs_ino_t dir, const char *name);  /* files and symlinks */
int kfs_rmdir(struct kfs_fs *fs, kfs_ino_t dir, const char *name);   /* must be empty */
/* Atomic; replaces an existing destination file (or empty directory) like POSIX rename. */
int kfs_rename(struct kfs_fs *fs, kfs_ino_t old_dir, const char *old_name,
               kfs_ino_t new_dir, const char *new_name);
int kfs_chmod(struct kfs_fs *fs, kfs_ino_t ino, uint32_t perm);

/* Return bytes transferred (short at end of file for read). Writing past the end extends the
 * file; holes read back as zeros. */
int64_t kfs_read(struct kfs_fs *fs, kfs_ino_t ino, uint64_t offset, void *buf, size_t len);
int64_t kfs_write(struct kfs_fs *fs, kfs_ino_t ino, uint64_t offset, const void *buf, size_t len);
int kfs_truncate(struct kfs_fs *fs, kfs_ino_t ino, uint64_t size);

/* Iterate a directory: start with *cookie = 0; returns 1 and fills *out, 0 at the end.
 * "." and ".." are returned. Stable across unrelated modifications of the directory. */
int kfs_readdir(struct kfs_fs *fs, kfs_ino_t dir, uint64_t *cookie, struct kfs_dirent *out);

const char *kfs_strerror(int err);
/* ---------------------------------------------------------------------------------------
 * Additions (milestone 2, K36FS owner). Everything above this line is frozen.
 * --------------------------------------------------------------------------------------- */
#define KFS_EPERM (-1)            /* e.g. kfs_link() on a directory */

/* Mount tuning; zero fields mean "default". */
struct kfs_mount_opts {
    uint32_t cache_blocks;        /* metadata cache size in 4 KiB blocks (default 4096 = 16 MiB) */
    uint32_t commit_every;        /* commit after this many operations (default 32; the
                                     journal also commits when full and on kfs_sync) */
};
int kfs_mount_ex(struct kfs_blockdev *dev, unsigned flags, const struct kfs_mount_opts *opts,
                 struct kfs_fs **out);

/* Format tuning (tests use small allocation groups to exercise multi-AG code). */
struct kfs_format_ext {
    uint32_t ag_blocks;           /* blocks per allocation group, 0 = 32512 (the maximum) */
};
int kfs_format_ex(struct kfs_blockdev *dev, const struct kfs_format_opts *opts,
                  const struct kfs_format_ext *ext);

/* Open-file support for the VFS: while an inode is held, removing its last name (unlink,
 * rmdir, rename over it) does not free it. It stays readable/writable with nlink 0, parked
 * on the on-disk orphan list, and is freed by the last kfs_inode_release() - or, after a
 * crash, by the next read-write mount. Holds are counted; kfs_unmount frees any inode still
 * held with nlink 0. */
int kfs_inode_hold(struct kfs_fs *fs, kfs_ino_t ino);
int kfs_inode_release(struct kfs_fs *fs, kfs_ino_t ino);

/* Read-only consistency check of an unmounted volume (a dirty journal is replayed in memory
 * only). Every problem is passed to report() as one line of text. Returns 0 if clean, the
 * number of problems found (> 0), or a negative KFS_E* if the check could not run. */
#define KFS_FSCK_VERBOSE 1u
int kfs_fsck(struct kfs_blockdev *dev, unsigned flags,
             void (*report)(void *ctx, const char *msg), void *ctx);

/* ---------------------------------------------------------------------------------------
 * Additions (milestone 4, users and permissions). Policy (who may do what) belongs to the
 * caller (the VFS); the library only stores what it is told.
 * --------------------------------------------------------------------------------------- */
/* Owner (uid, gid) recorded in every inode created by later kfs_create/kfs_mkdir/
 * kfs_symlink calls on this mount, until changed again. The default after mount is 0:0. */
void kfs_set_creds(struct kfs_fs *fs, uint32_t uid, uint32_t gid);
/* Change the owner of an inode; (uint32_t)-1 leaves that id unchanged (like chown(2)).
 * Sets ctime. One journalled transaction. Does NOT clear set-user/group-ID bits: the
 * caller decides (the VFS clears them as POSIX requires). */
#define KFS_ID_KEEP 0xFFFFFFFFu
int kfs_chown(struct kfs_fs *fs, kfs_ino_t ino, uint32_t uid, uint32_t gid);
/* Set access and modification times (ns since the epoch); KFS_TIME_KEEP leaves one alone.
 * ctime becomes "now". One journalled transaction. */
#define KFS_TIME_KEEP 0xFFFFFFFFFFFFFFFFull
int kfs_utimens(struct kfs_fs *fs, kfs_ino_t ino, uint64_t atime_ns, uint64_t mtime_ns);
/* Mode bits kept by kfs_create/kfs_mkdir/kfs_chmod: permissions plus set-user-ID (04000),
 * set-group-ID (02000) and sticky (01000). */
#define KFS_S_ISUID 04000u
#define KFS_S_ISGID 02000u
#define KFS_S_ISVTX 01000u
#endif
