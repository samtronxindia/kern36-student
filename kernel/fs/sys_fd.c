/* System calls on file descriptors: read/write and friends, close, dup*, fcntl, ioctl,
 * pipe, fstat, getdents64, poll, ...
 *
 * The pattern of each one:  f = fd_get(fd)  (EBADF if not open; takes a reference so the
 * description cannot vanish while the call sleeps)  ->  checks  ->  f->ops->...  ->
 * file_put(f). */
#include "syscall_io.h"
#include <kernel/perm.h>
#include <kernel/block.h>
#include <kernel/io.h>
#include <kernel/mm.h>
#include <kernel/pipe.h>
#include <kernel/proc.h>
#include <kernel/sched.h>
#include <kernel/string.h>
#include <kernel/timer.h>
#include <kernel/uapi_labs.h>       /* K36_WATCH_*: proc_watch_count (grading support) */

/* ---- read / write ------------------------------------------------------------------ */

static long rw(long fd, long ubuf, long count, int write, int64_t pos) {
    struct file *f = fd_get((int)fd);
    if (!f) return -VFS_EBADF;
    long r;
    if (count < 0) count = MAX_RW_COUNT;      /* size_t: "negative" means huge */
    if (count > MAX_RW_COUNT) count = MAX_RW_COUNT;
    struct io_buf b = { (char *)ubuf, (size_t)count, 0, 1 };
    if (pos >= 0 && !f->ops->lseek) {
        r = file_readable(f) || file_writable(f) ? -VFS_ESPIPE : -VFS_EBADF;
    } else if (pos >= 0) {
        uint64_t off = (uint64_t)pos;
        r = write ? file_write_at(f, &b, &off) : file_read_at(f, &b, &off);
    } else {
        r = write ? file_write_at(f, &b, 0) : file_read_at(f, &b, 0);
    }
    file_put(f);
    return r;
}

long sys_read(long fd, long buf, long count, long a3, long a4, long a5) {
    (void)a3; (void)a4; (void)a5;
    return rw(fd, buf, count, 0, -1);
}
long sys_write(long fd, long buf, long count, long a3, long a4, long a5) {
    (void)a3; (void)a4; (void)a5;
    return rw(fd, buf, count, 1, -1);
}
long sys_pread64(long fd, long buf, long count, long off, long a4, long a5) {
    (void)a4; (void)a5;
    if (off < 0) return -VFS_EINVAL;
    return rw(fd, buf, count, 0, off);
}
long sys_pwrite64(long fd, long buf, long count, long off, long a4, long a5) {
    (void)a4; (void)a5;
    if (off < 0) return -VFS_EINVAL;
    return rw(fd, buf, count, 1, off);
}

static long rwv(long fd, long uiov, long iovcnt, int write) {
    if (iovcnt < 0 || iovcnt > K_IOV_MAX) return -VFS_EINVAL;
    struct file *f = fd_get((int)fd);
    if (!f) return -VFS_EBADF;
    long r = 0;
    struct k_iovec *iov = 0;
    if (write ? !file_writable(f) : !file_readable(f)) { r = -VFS_EBADF; goto out; }
    if (!iovcnt) goto out;
    iov = kmalloc(sizeof *iov * (size_t)iovcnt);
    if (!iov) { r = -VFS_ENOMEM; goto out; }
    if (copy_from_user(iov, (const void *)uiov, sizeof *iov * (size_t)iovcnt) < 0) {
        r = -VFS_EFAULT;
        goto out;
    }
    uint64_t sum = 0;
    for (long i = 0; i < iovcnt; i++) {
        if (iov[i].iov_len > (uint64_t)INT64_MAX - sum) { r = -VFS_EINVAL; goto out; }
        sum += iov[i].iov_len;
    }
    long total = 0;
    for (long i = 0; i < iovcnt; i++) {
        if (!iov[i].iov_len) continue;
        size_t len = iov[i].iov_len;
        if (len > (uint64_t)(MAX_RW_COUNT - total)) len = (size_t)(MAX_RW_COUNT - total);
        struct io_buf b = { (char *)iov[i].iov_base, len, 0, 1 };
        int64_t n = write ? file_write_at(f, &b, 0) : file_read_at(f, &b, 0);
        if (n < 0) { r = total ? total : n; goto out; }
        total += n;
        if ((size_t)n < len || total >= MAX_RW_COUNT) break;  /* short transfer: stop */
    }
    r = total;
out:
    kfree(iov);
    file_put(f);
    return r;
}

long sys_readv(long fd, long iov, long cnt, long a3, long a4, long a5) {
    (void)a3; (void)a4; (void)a5;
    return rwv(fd, iov, cnt, 0);
}
long sys_writev(long fd, long iov, long cnt, long a3, long a4, long a5) {
    (void)a3; (void)a4; (void)a5;
    return rwv(fd, iov, cnt, 1);
}

long sys_lseek(long fd, long off, long whence, long a3, long a4, long a5) {
    (void)a3; (void)a4; (void)a5;
    struct file *f = fd_get((int)fd);
    if (!f) return -VFS_EBADF;
    long r;
    if (f->flags & K_O_PATH) r = -VFS_EBADF;
    else if (!f->ops->lseek) r = -VFS_ESPIPE;
    else if (whence < 0 || whence > 4) r = -VFS_EINVAL;
    else r = f->ops->lseek(f, off, (int)whence);
    file_put(f);
    return r;
}

/* ---- descriptors --------------------------------------------------------------------- */

long sys_close(long fd, long a1, long a2, long a3, long a4, long a5) {
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return fd_close((int)fd);
}

long sys_dup(long fd, long a1, long a2, long a3, long a4, long a5) {
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    proc_watch_count(K36_WATCH_DUP);
    struct file *f = fd_get((int)fd);
    if (!f) return -VFS_EBADF;
    int r = fd_install(f, 0);
    if (r < 0) file_put(f);
    return r;
}

long sys_dup2(long oldfd, long newfd, long a2, long a3, long a4, long a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    proc_watch_count(K36_WATCH_DUP);
    if ((int)oldfd == (int)newfd) {         /* valid oldfd: nothing to do */
        struct file *f = fd_get((int)oldfd);
        if (!f) return -VFS_EBADF;
        file_put(f);
        return newfd;
    }
    return fd_dup2((int)oldfd, (int)newfd, 0);
}

long sys_dup3(long oldfd, long newfd, long flags, long a3, long a4, long a5) {
    (void)a3; (void)a4; (void)a5;
    proc_watch_count(K36_WATCH_DUP);
    if (flags & ~(long)K_O_CLOEXEC) return -VFS_EINVAL;
    if ((int)oldfd == (int)newfd) return -VFS_EINVAL;
    return fd_dup2((int)oldfd, (int)newfd, (flags & K_O_CLOEXEC) != 0);
}

#define K_F_GETLK 5
#define K_F_SETLK 6
#define K_F_SETLKW 7
#define K_F_UNLCK 2
#define SETFL_MASK (K_O_APPEND | K_O_NONBLOCK | K_O_ASYNC | K_O_DIRECT | K_O_NOATIME)

long sys_fcntl(long fd, long cmd, long arg, long a3, long a4, long a5) {
    (void)a3; (void)a4; (void)a5;
    struct file *f = fd_get((int)fd);
    if (!f) return -VFS_EBADF;
    long r;
    switch (cmd) {
    case K_F_DUPFD: case K_F_DUPFD_CLOEXEC:
        proc_watch_count(K36_WATCH_DUP);
        if ((int)arg < 0 || (int)arg >= FD_LIMIT) { r = -VFS_EINVAL; break; }
        r = fd_install_min(file_get(f), (int)arg, cmd == K_F_DUPFD_CLOEXEC);
        if (r < 0) file_put(f);
        break;
    case K_F_GETFD:
        r = fd_get_cloexec((int)fd) ? K_FD_CLOEXEC : 0;
        break;
    case K_F_SETFD:
        r = fd_set_cloexec((int)fd, (arg & K_FD_CLOEXEC) != 0);
        break;
    case K_F_GETFL:
        r = f->flags | K_O_LARGEFILE;  /* 64-bit Linux reports O_LARGEFILE on every file */
        break;
    case K_F_SETFL:
        if (f->flags & K_O_PATH) { r = -VFS_EBADF; break; }
        f->flags = (f->flags & ~SETFL_MASK) | ((int)arg & SETFL_MASK);
        r = 0;
        break;
    case K_F_GETLK: {
        /* No record locks yet: every region is reported unlocked (struct flock.l_type). */
        int16_t t = K_F_UNLCK;
        r = copy_to_user((void *)arg, &t, sizeof t) < 0 ? -VFS_EFAULT : 0;
        break;
    }
    case K_F_SETLK: case K_F_SETLKW:
        r = 0;   /* accepted and ignored (single-user system, no lock manager yet) */
        break;
    default:
        r = -VFS_EINVAL;
    }
    file_put(f);
    return r;
}

long sys_ioctl(long fd, long cmd, long arg, long a3, long a4, long a5) {
    (void)a3; (void)a4; (void)a5;
    struct file *f = fd_get((int)fd);
    if (!f) return -VFS_EBADF;
    long r;
    unsigned c = (unsigned)cmd;
    int v;
    if (f->flags & K_O_PATH) {
        r = -VFS_EBADF;
    } else if (c == K_FIOCLEX || c == K_FIONCLEX) {
        r = fd_set_cloexec((int)fd, c == K_FIOCLEX);
    } else if (c == K_FIONBIO) {
        if (copy_from_user(&v, (const void *)arg, sizeof v) < 0) r = -VFS_EFAULT;
        else {
            f->flags = v ? f->flags | K_O_NONBLOCK : f->flags & ~K_O_NONBLOCK;
            r = 0;
        }
    } else if (c == K_FIONREAD && f->ops == &vfs_reg_fops) {
        struct vfs_stat st;
        r = vn_getattr(f->vn, &st);
        if (r >= 0) {
            v = st.size > f->off ? (int)(st.size - f->off > 0x7fffffff ? 0x7fffffff : st.size - f->off) : 0;
            r = copy_to_user((void *)arg, &v, sizeof v) < 0 ? -VFS_EFAULT : 0;
        }
    } else if (f->ops->ioctl) {
        r = f->ops->ioctl(f, (unsigned long)c, (unsigned long)arg);
    } else {
        r = -VFS_ENOTTY;
    }
    file_put(f);
    return r;
}

/* ---- pipes ------------------------------------------------------------------------------ */

long sys_pipe2(long ufds, long flags, long a2, long a3, long a4, long a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    proc_watch_count(K36_WATCH_PIPE);       /* pipe() comes here too */
    if (flags & ~(long)(K_O_NONBLOCK | K_O_CLOEXEC | K_O_DIRECT)) return -VFS_EINVAL;
    struct file *rd, *wr;
    int r = pipe_create((flags & K_O_NONBLOCK) != 0, &rd, &wr);
    if (r < 0) return r;
    int cloexec = (flags & K_O_CLOEXEC) != 0;
    int fds[2];
    fds[0] = fd_install(rd, cloexec);
    if (fds[0] < 0) { file_put(rd); file_put(wr); return fds[0]; }
    fds[1] = fd_install(wr, cloexec);
    if (fds[1] < 0) { fd_close(fds[0]); file_put(wr); return fds[1]; }
    if (copy_to_user((void *)ufds, fds, sizeof fds) < 0) {
        fd_close(fds[0]);
        fd_close(fds[1]);
        return -VFS_EFAULT;
    }
    return 0;
}

long sys_pipe(long ufds, long a1, long a2, long a3, long a4, long a5) {
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return sys_pipe2(ufds, 0, 0, 0, 0, 0);
}

/* ---- metadata through a descriptor --------------------------------------------------- */

long sys_fstat(long fd, long ubuf, long a2, long a3, long a4, long a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    struct file *f = fd_get((int)fd);
    if (!f) return -VFS_EBADF;
    struct vfs_stat st;
    long r = file_stat(f, &st);
    file_put(f);
    if (r < 0) return r;
    return stat_to_user(&st, (void *)ubuf);
}

static long do_fsync(long fd) {
    struct file *f = fd_get((int)fd);
    if (!f) return -VFS_EBADF;
    long r = -VFS_EINVAL;   /* pipes, terminals, /dev/null...: nothing to sync */
    if (f->flags & K_O_PATH) r = -VFS_EBADF;
    else if (f->vn.m && f->vn.m->ops->sync) r = f->vn.m->read_only ? 0 : f->vn.m->ops->sync(f->vn.m);
    else if (f->ops->name && !strcmp(f->ops->name, "block")) r = block_flush(f->priv) < 0 ? -VFS_EIO : 0;
    file_put(f);
    return r;
}
/* K36FS has one journal per volume: syncing a file commits the whole volume. */
long sys_fsync(long fd, long a1, long a2, long a3, long a4, long a5) {
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return do_fsync(fd);
}
long sys_fdatasync(long fd, long a1, long a2, long a3, long a4, long a5) {
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return do_fsync(fd);
}

long sys_ftruncate(long fd, long len, long a2, long a3, long a4, long a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    if (len < 0) return -VFS_EINVAL;
    struct file *f = fd_get((int)fd);
    if (!f) return -VFS_EBADF;
    long r;
    if (f->flags & K_O_PATH) r = -VFS_EBADF;
    else if (!file_writable(f) || !f->ops->truncate) r = -VFS_EINVAL;
    else r = f->ops->truncate(f, (uint64_t)len);
    file_put(f);
    return r;
}

long sys_fchmod(long fd, long mode, long a2, long a3, long a4, long a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    struct file *f = fd_get((int)fd);
    if (!f) return -VFS_EBADF;
    long r;
    if (f->flags & K_O_PATH) r = -VFS_EBADF;
    else if (f->vn.m) r = vfs_chmod_vnode(f->vn, (uint32_t)mode);
    else r = 0;   /* pipes and the console have no stored mode: accepted, nothing changes */
    file_put(f);
    return r;
}

/* fchown: the rules of chown (perm_chown) on the file open on fd. Pipes and the console
 * have no stored owner: only root may "change" it (nothing happens). */
long sys_fchown(long fd, long uid, long gid, long a3, long a4, long a5) {
    (void)a3; (void)a4; (void)a5;
    struct file *f = fd_get((int)fd);
    if (!f) return -VFS_EBADF;
    long r;
    if (f->flags & K_O_PATH) r = -VFS_EBADF;
    else if (f->vn.m) r = vfs_chown_vnode(f->vn, (uint32_t)uid, (uint32_t)gid);
    else r = perm_root();
    file_put(f);
    return r;
}

long sys_fchdir(long fd, long a1, long a2, long a3, long a4, long a5) {
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    struct file *f = fd_get((int)fd);
    if (!f) return -VFS_EBADF;
    long r = f->vn.m ? vfs_chdir_vnode(f->vn) : -VFS_ENOTDIR;
    file_put(f);
    return r;
}

static void statfs_to_k(const struct vfs_statfs *s, uint32_t dev, struct k_statfs *k) {
    memset(k, 0, sizeof *k);
    k->f_type = !strcmp(s->fstype, "devfs") ? K_DEVFS_MAGIC : !strcmp(s->fstype, "vfat") ? 0x4d44 /* MSDOS_SUPER_MAGIC */ : K36FS_MAGIC;
    k->f_bsize = s->block_size;
    k->f_blocks = s->total_blocks;
    k->f_bfree = s->free_blocks;
    k->f_bavail = s->free_blocks;
    k->f_files = s->total_inodes;
    k->f_ffree = s->free_inodes;
    k->f_fsid[0] = (int32_t)dev;
    k->f_namelen = VFS_NAME_MAX;
    k->f_frsize = s->block_size;
    k->f_flags = s->read_only ? K_ST_RDONLY : 0;
}

long statfs_to_user(struct vnode v, void *ubuf) {
    struct vfs_statfs s;
    struct vfs_stat st;
    int r = vfs_statfs_vnode(v, &s);
    if (r < 0) return r;
    if ((r = vn_getattr(v, &st)) < 0) return r;
    struct k_statfs k;
    statfs_to_k(&s, st.dev, &k);
    return copy_to_user(ubuf, &k, sizeof k) < 0 ? -VFS_EFAULT : 0;
}

long sys_fstatfs(long fd, long ubuf, long a2, long a3, long a4, long a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    struct file *f = fd_get((int)fd);
    if (!f) return -VFS_EBADF;
    long r;
    if (f->vn.m) {
        r = statfs_to_user(f->vn, (void *)ubuf);
    } else {
        /* pipes and the console opened by init: a small pseudo filesystem */
        struct k_statfs k;
        memset(&k, 0, sizeof k);
        k.f_type = f->ops->name && f->ops->name[0] == 'p' ? 0x50495045 /* PIPEFS_MAGIC */ : K_DEVFS_MAGIC;
        k.f_bsize = k.f_frsize = 4096;
        k.f_namelen = VFS_NAME_MAX;
        r = copy_to_user((void *)ubuf, &k, sizeof k) < 0 ? -VFS_EFAULT : 0;
    }
    file_put(f);
    return r;
}

/* ---- directories ------------------------------------------------------------------------ */

static uint8_t dtype(uint32_t mode) {
    switch (mode & VFS_S_IFMT) {
    case VFS_S_IFDIR: return K_DT_DIR;
    case VFS_S_IFREG: return K_DT_REG;
    case VFS_S_IFLNK: return K_DT_LNK;
    case VFS_S_IFCHR: return K_DT_CHR;
    case VFS_S_IFBLK: return K_DT_BLK;
    case VFS_S_IFIFO: return K_DT_FIFO;
    }
    return K_DT_UNKNOWN;
}

/* Fill the user buffer with as many struct linux_dirent64 records as fit. The directory
 * offset is the filesystem's cookie; when a record does not fit, the cookie is put back so
 * the next call returns that entry first. */
long sys_getdents64(long fd, long udirp, long count, long a3, long a4, long a5) {
    (void)a3; (void)a4; (void)a5;
    struct file *f = fd_get((int)fd);
    if (!f) return -VFS_EBADF;
    long r = 0;
    char *kbuf = 0;
    struct vfs_dirent *de = 0;
    if (!f->ops->readdir) { r = (f->flags & K_O_PATH) ? -VFS_EBADF : -VFS_ENOTDIR; goto out; }
    if (count <= 0) { r = -VFS_EINVAL; goto out; }
    size_t cap = (unsigned long)count < 65536 ? (size_t)count : 65536;
    kbuf = kmalloc(cap);
    de = kmalloc(sizeof *de);
    if (!kbuf || !de) { r = -VFS_ENOMEM; goto out; }
    size_t pos = 0;
    for (;;) {
        uint64_t saved = f->off;
        int e = f->ops->readdir(f, de);
        if (e < 0) { if (!pos) { r = e; goto out; } break; }
        if (e == 0) break;
        size_t namelen = strlen(de->name);
        size_t reclen = (offsetof(struct k_dirent64, d_name) + namelen + 1 + 7) & ~(size_t)7;
        if (pos + reclen > cap) {
            f->off = saved;
            if (!pos) { r = -VFS_EINVAL; goto out; }   /* buffer too small for one entry */
            break;
        }
        struct k_dirent64 *d = (struct k_dirent64 *)(kbuf + pos);
        memset(d, 0, reclen);
        d->d_ino = de->ino;
        d->d_off = (int64_t)f->off;
        d->d_reclen = (uint16_t)reclen;
        d->d_type = dtype(de->type);
        memcpy(d->d_name, de->name, namelen + 1);
        pos += reclen;
    }
    r = copy_to_user((void *)udirp, kbuf, pos) < 0 ? -VFS_EFAULT : (long)pos;
out:
    kfree(kbuf);
    kfree(de);
    file_put(f);
    return r;
}

/* ---- poll -------------------------------------------------------------------------------- */

/* Readiness of every entry; returns how many have nonzero revents. */
static int poll_scan(struct k_pollfd *p, long n) {
    int count = 0;
    for (long i = 0; i < n; i++) {
        p[i].revents = 0;
        if (p[i].fd < 0) continue;
        struct file *f = fd_get(p[i].fd);
        if (!f) {
            p[i].revents = K_POLLNVAL;
        } else {
            int ready = f->ops->poll ? f->ops->poll(f)
                                     : K_POLLIN | K_POLLRDNORM | K_POLLOUT | K_POLLWRNORM;
            p[i].revents = (int16_t)(ready & (p[i].events | K_POLLERR | K_POLLHUP));
            file_put(f);
        }
        if (p[i].revents) count++;
    }
    return count;
}

long sys_poll(long ufds, long nfds, long timeout, long a3, long a4, long a5) {
    (void)a3; (void)a4; (void)a5;
    if (nfds < 0 || nfds > FD_LIMIT) return -VFS_EINVAL;
    struct k_pollfd *p = 0;
    size_t bytes = sizeof *p * (size_t)nfds;
    if (nfds) {
        p = kmalloc(bytes);
        if (!p) return -VFS_ENOMEM;
        if (copy_from_user(p, (const void *)ufds, bytes) < 0) { kfree(p); return -VFS_EFAULT; }
    }
    int to = (int)timeout;
    uint64_t deadline = to > 0 ? timer_ns() + (uint64_t)to * 1000000ull : 0;
    long r;
    for (;;) {
        /* Check and sleep with interrupts off, so a wake-up from an interrupt handler
         * between the check and the sleep is not lost (see <kernel/sched.h>). */
        uint64_t fl = irq_save();
        r = poll_scan(p, nfds);
        if (r || to == 0) { irq_restore(fl); break; }
        int s;
        if (to < 0) {
            s = wq_sleep(io_poll_queue(), 1);
        } else {
            uint64_t now = timer_ns();
            if (now >= deadline) { irq_restore(fl); r = 0; break; }
            uint64_t left = (deadline - now + 999999) / 1000000;
            s = wq_sleep_timeout(io_poll_queue(), 1, left);
        }
        irq_restore(fl);
        if (s == -VFS_EINTR) { r = -VFS_EINTR; break; }
        if (s == -K_ETIMEDOUT) { r = poll_scan(p, nfds); break; }
    }
    if (r >= 0 && nfds && copy_to_user((void *)ufds, p, bytes) < 0) r = -VFS_EFAULT;
    kfree(p);
    return r;
}
