/* System calls that take path names: open/openat/creat, stat family, access, the
 * namespace operations and their *at() forms, cwd, umask, mount, sync, utimensat.
 *
 * Every path is copied in with path_from_user() (at most VFS_PATH_MAX bytes including the
 * NUL, else ENAMETOOLONG) before the VFS sees it. The plain forms are the *at() forms with
 * AT_FDCWD, exactly as in Linux. */
#include "syscall_io.h"
#include <kernel/block.h>
#include <kernel/mm.h>
#include <kernel/perm.h>
#include <kernel/string.h>

long path_from_user(const char *upath, char **out, int allow_empty) {
    char *k = kmalloc(VFS_PATH_MAX);
    if (!k) return -VFS_ENOMEM;
    long n = strncpy_from_user(k, upath, VFS_PATH_MAX);
    if (n < 0) { kfree(k); return n; }
    if (n == 0 && !allow_empty) { kfree(k); return -VFS_ENOENT; }
    *out = k;
    return n;
}

int at_start(int dirfd, const char *kpath, struct vnode *out) {
    out->m = 0;
    out->ino = 0;
    if (kpath[0] == '/') return 0;
    return vfs_dirfd_vnode(dirfd, out);
}

static uint64_t ns_sec(uint64_t ns) { return ns / 1000000000ull; }
static uint64_t ns_nsec(uint64_t ns) { return ns % 1000000000ull; }

int stat_to_user(const struct vfs_stat *s, void *ubuf) {
    struct k_stat k;
    memset(&k, 0, sizeof k);
    k.st_dev = s->dev + 1;                 /* never 0; distinct per mount */
    k.st_ino = s->ino;
    k.st_nlink = s->nlink;
    k.st_mode = s->mode;
    k.st_uid = s->uid;
    k.st_gid = s->gid;
    k.st_rdev = dev_encode_linux(s->rdev);
    k.st_size = (int64_t)s->size;
    k.st_blksize = s->blksize ? s->blksize : 4096;
    k.st_blocks = (int64_t)(s->blocks * (s->blksize ? s->blksize : 4096) / 512);
    k.st_atime_sec = ns_sec(s->atime_ns); k.st_atime_nsec = ns_nsec(s->atime_ns);
    k.st_mtime_sec = ns_sec(s->mtime_ns); k.st_mtime_nsec = ns_nsec(s->mtime_ns);
    k.st_ctime_sec = ns_sec(s->ctime_ns); k.st_ctime_nsec = ns_nsec(s->ctime_ns);
    return copy_to_user(ubuf, &k, sizeof k) < 0 ? -VFS_EFAULT : 0;
}

/* ---- open --------------------------------------------------------------------------- */

long sys_openat(long dirfd, long upath, long flags, long mode, long a4, long a5) {
    (void)a4; (void)a5;
    if ((flags & K_O_TMPFILE) == K_O_TMPFILE) return -95; /* EOPNOTSUPP: no O_TMPFILE */
    flags &= ~(long)VFS_O_KEXEC;      /* kernel-internal flag: never from user space */
    char *p;
    long r = path_from_user((const char *)upath, &p, 0);
    if (r < 0) return r;
    struct vnode start;
    struct file *f;
    if ((r = at_start((int)dirfd, p, &start)) == 0) {
        uint32_t perm = (uint32_t)mode & ~io_ctx_current()->umask & 07777;
        r = vfs_open_file(start, p, (int)flags, perm, &f);
    }
    kfree(p);
    if (r < 0) return r;
    r = fd_install(f, (flags & K_O_CLOEXEC) != 0);
    if (r < 0) file_put(f);
    return r;
}

long sys_open(long upath, long flags, long mode, long a3, long a4, long a5) {
    (void)a3; (void)a4; (void)a5;
    return sys_openat(K_AT_FDCWD, upath, flags, mode, 0, 0);
}

long sys_creat(long upath, long mode, long a2, long a3, long a4, long a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    return sys_openat(K_AT_FDCWD, upath, K_O_CREAT | K_O_WRONLY | K_O_TRUNC, mode, 0, 0);
}

/* ---- stat ---------------------------------------------------------------------------- */

long sys_newfstatat(long dirfd, long upath, long ubuf, long flags, long a4, long a5) {
    (void)a4; (void)a5;
    if (flags & ~(long)(K_AT_SYMLINK_NOFOLLOW | K_AT_EMPTY_PATH | K_AT_NO_AUTOMOUNT)) return -VFS_EINVAL;
    char *p;
    long r = path_from_user((const char *)upath, &p, (flags & K_AT_EMPTY_PATH) != 0);
    if (r < 0) return r;
    struct vfs_stat st;
    struct vnode start, v;
    if (r == 0) {                       /* AT_EMPTY_PATH: the file open on dirfd itself */
        kfree(p);
        if ((int)dirfd != K_AT_FDCWD) return sys_fstat(dirfd, ubuf, 0, 0, 0, 0);
        if ((r = vfs_dirfd_vnode(K_AT_FDCWD, &v)) < 0) return r;
        if ((r = vn_getattr(v, &st)) < 0) return r;
        return stat_to_user(&st, (void *)ubuf);
    }
    if ((r = at_start((int)dirfd, p, &start)) == 0)
        r = vfs_resolve_at(start, p, !(flags & K_AT_SYMLINK_NOFOLLOW), &v, &st);
    kfree(p);
    if (r < 0) return r;
    return stat_to_user(&st, (void *)ubuf);
}

long sys_stat(long upath, long ubuf, long a2, long a3, long a4, long a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    return sys_newfstatat(K_AT_FDCWD, upath, ubuf, 0, 0, 0);
}
long sys_lstat(long upath, long ubuf, long a2, long a3, long a4, long a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    return sys_newfstatat(K_AT_FDCWD, upath, ubuf, K_AT_SYMLINK_NOFOLLOW, 0, 0);
}

/* access/faccessat: "may the REAL user do this?" (AT_EACCESS: the effective ids instead).
 * The whole check, including the search permission of every directory on the path, runs
 * with the real ids (perm_use_real_ids). W_OK on a read-only filesystem is EROFS. */
long sys_faccessat(long dirfd, long upath, long mode, long flags, long a4, long a5) {
    (void)a4; (void)a5;
    if (mode & ~7L) return -VFS_EINVAL;
    if (flags & ~(long)(K_AT_EACCESS | K_AT_SYMLINK_NOFOLLOW | K_AT_EMPTY_PATH)) return -VFS_EINVAL;
    char *p;
    long r = path_from_user((const char *)upath, &p, 0);
    if (r < 0) return r;
    struct vnode start, v;
    struct vfs_stat st;
    int real = !(flags & K_AT_EACCESS);
    if (real) perm_use_real_ids(1);
    if ((r = at_start((int)dirfd, p, &start)) == 0)
        r = vfs_resolve_at(start, p, !(flags & K_AT_SYMLINK_NOFOLLOW), &v, &st);
    kfree(p);
    if (r == 0) {
        int special = VFS_S_ISCHR(st.mode) || VFS_S_ISBLK(st.mode);
        if ((mode & K_W_OK) && v.m->read_only && !special) r = -VFS_EROFS;
        else r = perm_may(&st, (int)mode);   /* R_OK, W_OK, X_OK = MAY_READ, MAY_WRITE, MAY_EXEC */
    }
    if (real) perm_use_real_ids(0);
    return r;
}
long sys_access(long upath, long mode, long a2, long a3, long a4, long a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    return sys_faccessat(K_AT_FDCWD, upath, mode, 0, 0, 0);
}

/* ---- working directory and umask ------------------------------------------------------ */

long sys_getcwd(long ubuf, long size, long a2, long a3, long a4, long a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    char *k = kmalloc(VFS_PATH_MAX);
    if (!k) return -VFS_ENOMEM;
    long r = vfs_getcwd(k, VFS_PATH_MAX);
    if (r >= 0) {
        if ((unsigned long)size < (unsigned long)r + 1) r = -VFS_ERANGE;
        else if (copy_to_user((void *)ubuf, k, (size_t)r + 1) < 0) r = -VFS_EFAULT;
        else r = r + 1;               /* the system call returns the length with the NUL */
    }
    kfree(k);
    return r;
}

long sys_chdir(long upath, long a1, long a2, long a3, long a4, long a5) {
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    char *p;
    long r = path_from_user((const char *)upath, &p, 0);
    if (r < 0) return r;
    r = vfs_chdir(p);
    kfree(p);
    return r;
}

long sys_umask(long mask, long a1, long a2, long a3, long a4, long a5) {
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    struct io_ctx *c = io_ctx_current();
    long old = c->umask;
    c->umask = (uint32_t)mask & 0777;
    return old;
}

/* ---- namespace operations ------------------------------------------------------------- */

/* Copy one path and find where it starts: the common prologue of the *at() calls. */
static long at_path(long dirfd, long upath, char **p, struct vnode *start) {
    long r = path_from_user((const char *)upath, p, 0);
    if (r < 0) return r;
    if ((r = at_start((int)dirfd, *p, start)) < 0) { kfree(*p); return r; }
    return 0;
}

long sys_mkdirat(long dirfd, long upath, long mode, long a3, long a4, long a5) {
    (void)a3; (void)a4; (void)a5;
    char *p;
    struct vnode s;
    long r = at_path(dirfd, upath, &p, &s);
    if (r < 0) return r;
    r = vfs_mkdir_at(s, p, (uint32_t)mode & ~io_ctx_current()->umask & 01777);
    kfree(p);
    return r;
}
long sys_mkdir(long upath, long mode, long a2, long a3, long a4, long a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    return sys_mkdirat(K_AT_FDCWD, upath, mode, 0, 0, 0);
}

long sys_unlinkat(long dirfd, long upath, long flags, long a3, long a4, long a5) {
    (void)a3; (void)a4; (void)a5;
    if (flags & ~(long)K_AT_REMOVEDIR) return -VFS_EINVAL;
    char *p;
    struct vnode s;
    long r = at_path(dirfd, upath, &p, &s);
    if (r < 0) return r;
    r = (flags & K_AT_REMOVEDIR) ? vfs_rmdir_at(s, p) : vfs_unlink_at(s, p);
    kfree(p);
    return r;
}
long sys_unlink(long upath, long a1, long a2, long a3, long a4, long a5) {
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return sys_unlinkat(K_AT_FDCWD, upath, 0, 0, 0, 0);
}
long sys_rmdir(long upath, long a1, long a2, long a3, long a4, long a5) {
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return sys_unlinkat(K_AT_FDCWD, upath, K_AT_REMOVEDIR, 0, 0, 0);
}

long sys_renameat(long odirfd, long uold, long ndirfd, long unew, long a4, long a5) {
    (void)a4; (void)a5;
    char *op, *np;
    struct vnode os, ns;
    long r = at_path(odirfd, uold, &op, &os);
    if (r < 0) return r;
    if ((r = at_path(ndirfd, unew, &np, &ns)) < 0) { kfree(op); return r; }
    r = vfs_rename_at(os, op, ns, np);
    kfree(op);
    kfree(np);
    return r;
}
long sys_rename(long uold, long unew, long a2, long a3, long a4, long a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    return sys_renameat(K_AT_FDCWD, uold, K_AT_FDCWD, unew, 0, 0);
}

long sys_linkat(long odirfd, long uold, long ndirfd, long unew, long flags, long a5) {
    (void)a5;
    if (flags & ~(long)(K_AT_SYMLINK_FOLLOW | K_AT_EMPTY_PATH)) return -VFS_EINVAL;
    char *op, *np;
    struct vnode os, ns;
    long r = at_path(odirfd, uold, &op, &os);
    if (r < 0) return r;
    if ((r = at_path(ndirfd, unew, &np, &ns)) < 0) { kfree(op); return r; }
    r = vfs_link_at(os, op, ns, np, (flags & K_AT_SYMLINK_FOLLOW) != 0);
    kfree(op);
    kfree(np);
    return r;
}
long sys_link(long uold, long unew, long a2, long a3, long a4, long a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    return sys_linkat(K_AT_FDCWD, uold, K_AT_FDCWD, unew, 0, 0);
}

long sys_symlinkat(long utarget, long ndirfd, long ulink, long a3, long a4, long a5) {
    (void)a3; (void)a4; (void)a5;
    char *t, *lp;
    struct vnode s;
    long r = path_from_user((const char *)utarget, &t, 0);
    if (r < 0) return r;
    if ((r = at_path(ndirfd, ulink, &lp, &s)) < 0) { kfree(t); return r; }
    r = vfs_symlink_at(t, s, lp);
    kfree(t);
    kfree(lp);
    return r;
}
long sys_symlink(long utarget, long ulink, long a2, long a3, long a4, long a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    return sys_symlinkat(utarget, K_AT_FDCWD, ulink, 0, 0, 0);
}

long sys_readlinkat(long dirfd, long upath, long ubuf, long size, long a4, long a5) {
    (void)a4; (void)a5;
    if (size <= 0) return -VFS_EINVAL;
    char *p;
    struct vnode s;
    long r = at_path(dirfd, upath, &p, &s);
    if (r < 0) return r;
    char *k = kmalloc(VFS_PATH_MAX);
    if (!k) { kfree(p); return -VFS_ENOMEM; }
    r = vfs_readlink_at(s, p, k, VFS_PATH_MAX);
    if (r >= 0) {
        if (r > size) r = size;       /* truncated, not NUL-terminated: POSIX readlink */
        if (copy_to_user((void *)ubuf, k, (size_t)r) < 0) r = -VFS_EFAULT;
    }
    kfree(k);
    kfree(p);
    return r;
}
long sys_readlink(long upath, long ubuf, long size, long a3, long a4, long a5) {
    (void)a3; (void)a4; (void)a5;
    return sys_readlinkat(K_AT_FDCWD, upath, ubuf, size, 0, 0);
}

/* ---- attributes --------------------------------------------------------------------------- */

static long resolve_user(long dirfd, long upath, int follow, struct vnode *v, struct vfs_stat *st) {
    char *p;
    struct vnode s;
    long r = at_path(dirfd, upath, &p, &s);
    if (r < 0) return r;
    r = vfs_resolve_at(s, p, follow, v, st);
    kfree(p);
    return r;
}

/* The fchmodat system call has no flags argument (that is fchmodat2, not implemented). */
long sys_fchmodat(long dirfd, long upath, long mode, long a3, long a4, long a5) {
    (void)a3; (void)a4; (void)a5;
    struct vnode v;
    struct vfs_stat st;
    long r = resolve_user(dirfd, upath, 1, &v, &st);
    if (r < 0) return r;
    if (VFS_S_ISCHR(st.mode) || VFS_S_ISBLK(st.mode)) return -VFS_EPERM; /* devfs modes are fixed */
    return vfs_chmod_vnode(v, (uint32_t)mode);
}
long sys_chmod(long upath, long mode, long a2, long a3, long a4, long a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    return sys_fchmodat(K_AT_FDCWD, upath, mode, 0, 0, 0);
}

/* chown family: the rules are in perm_chown (<kernel/perm.h>): root may give a file to
 * anyone; the owner may only change its group to one of its own groups. -1 = unchanged. */
long sys_fchownat(long dirfd, long upath, long uid, long gid, long flags, long a5) {
    (void)a5;
    if (flags & ~(long)(K_AT_SYMLINK_NOFOLLOW | K_AT_EMPTY_PATH)) return -VFS_EINVAL;
    char *p;
    long r = path_from_user((const char *)upath, &p, (flags & K_AT_EMPTY_PATH) != 0);
    if (r < 0) return r;
    struct vnode s, v;
    struct vfs_stat st;
    if (r == 0) {                       /* AT_EMPTY_PATH: the file open on dirfd */
        kfree(p);
        if ((int)dirfd != K_AT_FDCWD) return sys_fchown(dirfd, uid, gid, 0, 0, 0);
        if ((r = vfs_dirfd_vnode(K_AT_FDCWD, &v)) < 0) return r;
        return vfs_chown_vnode(v, (uint32_t)uid, (uint32_t)gid);
    }
    if ((r = at_start((int)dirfd, p, &s)) == 0)
        r = vfs_resolve_at(s, p, !(flags & K_AT_SYMLINK_NOFOLLOW), &v, &st);
    kfree(p);
    if (r < 0) return r;
    return vfs_chown_vnode(v, (uint32_t)uid, (uint32_t)gid);
}
long sys_chown(long upath, long uid, long gid, long a3, long a4, long a5) {
    (void)a3; (void)a4; (void)a5;
    return sys_fchownat(K_AT_FDCWD, upath, uid, gid, 0, 0);
}
long sys_lchown(long upath, long uid, long gid, long a3, long a4, long a5) {
    (void)a3; (void)a4; (void)a5;
    return sys_fchownat(K_AT_FDCWD, upath, uid, gid, K_AT_SYMLINK_NOFOLLOW, 0);
}

long sys_truncate(long upath, long len, long a2, long a3, long a4, long a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    if (len < 0) return -VFS_EINVAL;
    struct vnode v;
    struct vfs_stat st;
    long r = resolve_user(K_AT_FDCWD, upath, 1, &v, &st);
    if (r < 0) return r;
    return vfs_truncate_vnode(v, (uint64_t)len);
}

/* utimensat(dirfd, path, times[2], flags); path NULL = futimens(dirfd, times).
 * times NULL or both UTIME_NOW: "touch": the owner, root, or anyone with write permission.
 * Explicit times: only the owner or root (EPERM). Both UTIME_OMIT: nothing to do. */
static long utimens_vnode(struct vnode v, const struct k_timespec *ts) {
    uint64_t now = vfs_now_ns(), t[2];
    int explicit_times = 0, omit = 0;
    for (int i = 0; i < 2; i++) {
        if (!ts || ts[i].tv_nsec == K_UTIME_NOW) t[i] = now;
        else if (ts[i].tv_nsec == K_UTIME_OMIT) { t[i] = VFS_TIME_KEEP; omit++; }
        else {
            if (ts[i].tv_sec < 0) return -VFS_EINVAL;   /* times before 1970 are not stored */
            t[i] = (uint64_t)ts[i].tv_sec * 1000000000ull + (uint64_t)ts[i].tv_nsec;
            explicit_times = 1;
        }
    }
    if (omit == 2) return 0;
    return vfs_utimens_vnode(v, t[0], t[1], explicit_times);
}

long sys_utimensat(long dirfd, long upath, long utimes, long flags, long a4, long a5) {
    (void)a4; (void)a5;
    if (flags & ~(long)(K_AT_SYMLINK_NOFOLLOW | K_AT_EMPTY_PATH)) return -VFS_EINVAL;
    struct k_timespec ts[2];
    if (utimes) {
        if (copy_from_user(ts, (const void *)utimes, sizeof ts) < 0) return -VFS_EFAULT;
        for (int i = 0; i < 2; i++)
            if (ts[i].tv_nsec != K_UTIME_NOW && ts[i].tv_nsec != K_UTIME_OMIT &&
                (ts[i].tv_nsec < 0 || ts[i].tv_nsec >= 1000000000)) return -VFS_EINVAL;
    }
    const struct k_timespec *tp = utimes ? ts : 0;
    long r;
    if (!upath) {                     /* futimens(fd, times): the file open on dirfd */
        struct file *f = fd_get((int)dirfd);
        if (!f) return -VFS_EBADF;
        r = f->vn.m ? utimens_vnode(f->vn, tp) : 0;   /* pipes, the console: nothing stored */
        file_put(f);
        return r;
    }
    struct vnode v;
    struct vfs_stat st;
    char *p;
    r = path_from_user((const char *)upath, &p, (flags & K_AT_EMPTY_PATH) != 0);
    if (r < 0) return r;
    if (r == 0) {
        kfree(p);
        if ((int)dirfd == K_AT_FDCWD) {
            if ((r = vfs_dirfd_vnode(K_AT_FDCWD, &v)) < 0) return r;
            return utimens_vnode(v, tp);
        }
        struct file *f = fd_get((int)dirfd);
        if (!f) return -VFS_EBADF;
        r = f->vn.m ? utimens_vnode(f->vn, tp) : 0;
        file_put(f);
        return r;
    }
    struct vnode s;
    if ((r = at_start((int)dirfd, p, &s)) == 0)
        r = vfs_resolve_at(s, p, !(flags & K_AT_SYMLINK_NOFOLLOW), &v, &st);
    kfree(p);
    return r < 0 ? r : utimens_vnode(v, tp);
}

/* ---- filesystems -------------------------------------------------------------------------- */

long sys_statfs(long upath, long ubuf, long a2, long a3, long a4, long a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    struct vnode v;
    struct vfs_stat st;
    long r = resolve_user(K_AT_FDCWD, upath, 1, &v, &st);
    if (r < 0) return r;
    return statfs_to_user(v, (void *)ubuf);
}

long sys_sync(long a0, long a1, long a2, long a3, long a4, long a5) {
    (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    vfs_sync();
    return 0;
}

#define MS_RDONLY 1
#define MS_SILENT 32768
/* nosuid nodev noexec noatime nodiratime relatime: meaningless here, accepted */
#define MS_IGNORED (2 | 4 | 8 | 1024 | 2048 | (1 << 21))
#define MNT_FORCE 1
#define MNT_DETACH 2
#define MNT_EXPIRE 4
#define UMOUNT_NOFOLLOW 8

/* mount(source, target, fstype, flags, data): a K36FS volume (or, with fstype "vfat", a
 * FAT32 volume: kernel/fs/fat/, milestone 5) on a block device named
 * "/dev/NAME" or "NAME". Mounting "/" when no root is mounted makes it the root (and
 * mounts devfs on its /dev). MS_RDONLY is honoured; remount, bind and move mounts are not
 * supported (EINVAL). */
long sys_mount(long usrc, long utarget, long ufstype, long flags, long data, long a5) {
    (void)data; (void)a5;
    if ((flags & 0xffff0000L) == 0xC0ED0000L) flags &= 0xffff;  /* old MS_MGC_VAL magic */
    if (perm_root() < 0) return -VFS_EPERM;          /* only root mounts (milestone 4) */
    if (flags & ~(long)(MS_RDONLY | MS_SILENT | MS_IGNORED)) return -VFS_EINVAL;
    char *src, *target, *type = 0;
    long r = path_from_user((const char *)usrc, &src, 0);
    if (r < 0) return r;
    if ((r = path_from_user((const char *)utarget, &target, 0)) < 0) { kfree(src); return r; }
    if (ufstype && (r = path_from_user((const char *)ufstype, &type, 1)) < 0) goto out;
    if (type && type[0] && strcmp(type, "k36fs") && strcmp(type, "vfat") && strcmp(type, "fat") &&
        strcmp(type, "msdos")) { r = -VFS_ENODEV; goto out; }
    const char *dev = src;
    if (!strncmp(dev, "/dev/", 5)) dev += 5;
    r = vfs_mount_type(dev, target, (flags & MS_RDONLY) ? VFS_MOUNT_RDONLY : 0, type);
    if (r == -VFS_ENXIO) r = -VFS_ENOENT;   /* no such device: as Linux reports a bad source */
out:
    kfree(src);
    kfree(target);
    kfree(type);
    return r;
}

long sys_umount2(long utarget, long flags, long a2, long a3, long a4, long a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    if (perm_root() < 0) return -VFS_EPERM;
    if (flags & ~(long)(MNT_FORCE | MNT_DETACH | MNT_EXPIRE | UMOUNT_NOFOLLOW)) return -VFS_EINVAL;
    char *p;
    long r = path_from_user((const char *)utarget, &p, 0);
    if (r < 0) return r;
    r = vfs_umount(p);
    kfree(p);
    return r;
}
