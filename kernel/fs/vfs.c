/* VFS core: mount table, path resolution, the namespace operations, and the kernel's
 * descriptor-based convenience API.
 *
 * A vnode is (mount, inode number). Filesystems are driven only through the per-mount
 * struct vfs_fs_ops (see vfs.h), so the code here knows nothing about K36FS or devfs. Path
 * walking is iterative per component and recursive only when it follows a symlink (bounded
 * by VFS_SYMLOOP_MAX). Relative paths start at a directory given by the caller (the *at()
 * system calls) or at the current I/O context's working directory (<kernel/file.h>).
 * Open file descriptions and descriptor tables live in file.c and fdtable.c.
 * See docs/vfs.md (milestone 2) and docs/io.md (milestone 3).
 *
 * Milestone 4: every operation asks kernel/fs/perm.c (<kernel/perm.h>) for permission:
 * search (x) on each directory of a path walk, read/write on open, write+search on the
 * parent directory (and the sticky rule) for every namespace change, owner rules for
 * chmod/chown/utimens. New inodes are owned by the caller's effective ids (set_creds op). */
#include <kernel/vfs.h>
#include <kernel/file.h>
#include <kernel/block.h>
#include <kernel/mm.h>
#include <kernel/perm.h>
#include <kernel/printk.h>
#include <kernel/string.h>
#include <kernel/uapi_io.h>

static struct vfs_mount mounts[VFS_MAX_MOUNTS];
uint64_t vfs_ns_gen = 1;
static void ns_changed(void) { vfs_ns_gen++; }

void vfs_init(void) {
    memset(mounts, 0, sizeof mounts);
    vfs_ns_gen = 1;
}

/* ---- errors ---------------------------------------------------------------------- */

const char *vfs_strerror(int err) {
    if (err < 0) err = -err;
    switch (err) {
    case 0: return "Success";
    case VFS_EPERM: return "Operation not permitted";
    case VFS_ENOENT: return "No such file or directory";
    case VFS_EINTR: return "Interrupted system call";
    case VFS_EIO: return "Input/output error";
    case VFS_ENXIO: return "No such device or address";
    case VFS_E2BIG: return "Argument list too long";
    case VFS_EBADF: return "Bad file descriptor";
    case VFS_EAGAIN: return "Resource temporarily unavailable";
    case VFS_ENOMEM: return "Cannot allocate memory";
    case VFS_EACCES: return "Permission denied";
    case VFS_EFAULT: return "Bad address";
    case VFS_EBUSY: return "Device or resource busy";
    case VFS_EEXIST: return "File exists";
    case VFS_EXDEV: return "Invalid cross-device link";
    case VFS_ENODEV: return "No such device";
    case VFS_ENOTDIR: return "Not a directory";
    case VFS_EISDIR: return "Is a directory";
    case VFS_EINVAL: return "Invalid argument";
    case VFS_ENFILE: return "Too many open files in system";
    case VFS_EMFILE: return "Too many open files";
    case VFS_ENOTTY: return "Inappropriate ioctl for device";
    case VFS_EFBIG: return "File too large";
    case VFS_ENOSPC: return "No space left on device";
    case VFS_ESPIPE: return "Illegal seek";
    case VFS_EROFS: return "Read-only file system";
    case VFS_EMLINK: return "Too many links";
    case VFS_EPIPE: return "Broken pipe";
    case VFS_ERANGE: return "Result too large";
    case VFS_ENAMETOOLONG: return "File name too long";
    case VFS_ENOSYS: return "Function not implemented";
    case VFS_ENOTEMPTY: return "Directory not empty";
    case VFS_ELOOP: return "Too many levels of symbolic links";
    case VFS_ENODATA: return "No data available";
    case VFS_EOVERFLOW: return "Value too large for defined data type";
    }
    return "Unknown error";
}

/* ---- mounts ---------------------------------------------------------------------- */

static struct vfs_mount *root_mount(void) {
    for (int i = 0; i < VFS_MAX_MOUNTS; i++)
        if (mounts[i].used && !mounts[i].parent) return &mounts[i];
    return 0;
}
int vfs_root_mounted(void) { return root_mount() != 0; }

const struct vfs_mount *vfs_get_mount(int index) {
    int k = 0;
    for (int i = 0; i < VFS_MAX_MOUNTS; i++)
        if (mounts[i].used && k++ == index) return &mounts[i];
    return 0;
}

const struct vfs_mount *vfs_mount_of_device(const struct block_device *dev) {
    for (int i = 0; i < VFS_MAX_MOUNTS; i++) {
        const struct vfs_mount *m = &mounts[i];
        if (!m->used || !m->dev) continue;
        if (m->dev == dev || dev->parent == m->dev || m->dev->parent == dev) return m;
    }
    return 0;
}

static uint32_t mount_index(const struct vfs_mount *m) { return (uint32_t)(m - mounts); }

/* The mount that covers directory v, if any. */
static struct vfs_mount *mount_on(struct vnode v) {
    if (!v.m) return 0;
    for (int i = 0; i < VFS_MAX_MOUNTS; i++)
        if (mounts[i].used && mounts[i].parent == v.m && mounts[i].covered == v.ino) return &mounts[i];
    return 0;
}

int vfs_is_mountpoint(struct vnode v) {
    return mount_on(v) != 0 || (v.m && v.ino == v.m->root);
}

/* Pin a vnode: the mount cannot be unmounted and the inode is not freed when its last name
 * goes away (K36FS hold), until vn_release. */
int vn_hold(struct vnode v) {
    if (!v.m) return 0;
    if (v.m->ops->hold) {
        int r = v.m->ops->hold(v.m, v.ino);
        if (r < 0) return r;
    }
    v.m->refs++;
    return 0;
}
void vn_release(struct vnode v) {
    if (!v.m) return;
    if (v.m->ops->release) v.m->ops->release(v.m, v.ino);
    v.m->refs--;
}

int vfs_open_count(void) { return file_count(); }

/* ---- vnode helpers --------------------------------------------------------------- */

static int vn_stat(struct vnode v, struct vfs_stat *st) {
    int r = v.m->ops->getattr(v.m, v.ino, st);
    if (r >= 0) st->dev = mount_index(v.m);
    return r;
}
int vn_getattr(struct vnode v, struct vfs_stat *st) {
    if (!v.m) return -VFS_EBADF;
    return vn_stat(v, st);
}

static int vn_root(struct vnode *out) {
    struct vfs_mount *m = root_mount();
    if (!m) return -VFS_ENODEV;
    out->m = m;
    out->ino = m->root;
    return 0;
}

static int vn_eq(struct vnode a, struct vnode b) { return a.m == b.m && a.ino == b.ino; }

static int is_dot(const char *n) { return n[0] == '.' && !n[1]; }
static int is_dotdot(const char *n) { return n[0] == '.' && n[1] == '.' && !n[2]; }

/* ".." of directory v, crossing mount boundaries upwards; the namespace root is its own
 * parent. */
static int vn_parent(struct vnode v, struct vnode *out) {
    while (v.ino == v.m->root && v.m->parent) {
        v.ino = v.m->covered;
        v.m = v.m->parent;
    }
    if (v.ino == v.m->root) { *out = v; return 0; }
    out->m = v.m;
    return v.m->ops->lookup(v.m, v.ino, "..", &out->ino);
}

/* The directory entry itself, without crossing into a filesystem mounted on it (used by
 * operations that change the namespace). */
static int vn_lookup_raw(struct vnode dir, const char *name, struct vnode *out) {
    out->m = dir.m;
    return dir.m->ops->lookup(dir.m, dir.ino, name, &out->ino);
}

/* Look up one name in directory `dir`, as a path walk sees it: "." and ".." are handled
 * here, and a directory with a filesystem mounted on it is replaced by that mount's root. */
static int vn_lookup(struct vnode dir, const char *name, struct vnode *out) {
    if (is_dot(name)) { *out = dir; return 0; }
    if (is_dotdot(name)) return vn_parent(dir, out);
    int r = vn_lookup_raw(dir, name, out);
    if (r < 0) return r;
    struct vfs_mount *c = mount_on(*out);
    if (c) { out->m = c; out->ino = c->root; }
    return 0;
}

/* Where relative paths start: start itself if given, else the current context's cwd, else
 * the root directory. */
static int start_vnode(struct vnode start, struct vnode *out) {
    if (start.m) { *out = start; return 0; }
    struct io_ctx *c = io_ctx_current();
    if (c->cwd.m) { *out = c->cwd; return 0; }
    return vn_root(out);
}
static const struct vnode CWD = { 0, 0 };

/* ---- path resolution ------------------------------------------------------------- */

static int check_path(const char *path) {
    if (!path) return -VFS_EINVAL;
    size_t n = strnlen(path, VFS_PATH_MAX);
    if (n >= VFS_PATH_MAX) return -VFS_ENAMETOOLONG;
    if (!n) return -VFS_ENOENT;
    return 0;
}

static int walk(struct vnode start, const char *path, int follow_last, int *links,
                struct vnode *out, struct vfs_stat *out_st);
static int walk_loop(struct vnode *curp, struct vfs_stat *stp, const char *path, int follow_last,
                     int *links, char *name);

/* Read the target of symlink v (NUL terminated) into a fresh heap buffer. */
static int read_link_alloc(struct vnode v, char **out) {
    char *t = kmalloc(VFS_PATH_MAX);
    if (!t) return -VFS_ENOMEM;
    int n = v.m->ops->readlink(v.m, v.ino, t, VFS_PATH_MAX - 1);
    if (n < 0) { kfree(t); return n; }
    if (n >= VFS_PATH_MAX - 1) { kfree(t); return -VFS_ENAMETOOLONG; }
    t[n] = 0;
    if (!n) { kfree(t); return -VFS_ENOENT; } /* empty symlinks resolve to nothing */
    *out = t;
    return 0;
}

/* Resolve `path` starting at directory `start` (ignored for absolute paths). Every
 * component but the last must be a directory (or a symlink to one); the last symlink is
 * followed only if follow_last or the path has a trailing slash. A trailing slash also
 * requires the result to be a directory. `links` counts symlinks followed across nested
 * resolutions. */
static int walk(struct vnode start, const char *path, int follow_last, int *links,
                struct vnode *out, struct vfs_stat *out_st) {
    int r = check_path(path);
    if (r < 0) return r;
    struct vnode cur = start;
    if (path[0] == '/' && (r = vn_root(&cur)) < 0) return r;
    if (!cur.m) return -VFS_ENODEV;
    struct vfs_stat st;
    if ((r = vn_stat(cur, &st)) < 0) return r;
    /* Heap, not stack: walk recurses once per nested symlink (up to VFS_SYMLOOP_MAX). */
    char *name = kmalloc(VFS_NAME_MAX + 1);
    if (!name) return -VFS_ENOMEM;
    r = walk_loop(&cur, &st, path, follow_last, links, name);
    kfree(name);
    if (r < 0) return r;
    size_t plen = strlen(path);
    if (path[plen - 1] == '/' && !VFS_S_ISDIR(st.mode)) return -VFS_ENOTDIR;
    *out = cur;
    if (out_st) *out_st = st;
    return 0;
}

static int walk_loop(struct vnode *curp, struct vfs_stat *stp, const char *path, int follow_last,
                     int *links, char *name) {
    struct vnode cur = *curp;
    struct vfs_stat st = *stp;
    int r;
    const char *p = path;
    for (;;) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *e = p;
        while (*e && *e != '/') e++;
        size_t len = (size_t)(e - p);
        if (len > VFS_NAME_MAX) return -VFS_ENAMETOOLONG;
        memcpy(name, p, len);
        name[len] = 0;
        const char *rest = e;
        while (*rest == '/') rest++;
        int last = !*rest, slash_after = *e == '/';
        if (!VFS_S_ISDIR(st.mode)) return -VFS_ENOTDIR;
        if ((r = perm_may(&st, MAY_EXEC)) < 0) return r;    /* search permission */
        struct vnode next;
        if ((r = vn_lookup(cur, name, &next)) < 0) return r;
        if ((r = vn_stat(next, &st)) < 0) return r;
        if (VFS_S_ISLNK(st.mode) && (!last || follow_last || slash_after)) {
            if (++*links > VFS_SYMLOOP_MAX) return -VFS_ELOOP;
            char *target;
            if ((r = read_link_alloc(next, &target)) < 0) return r;
            r = walk(cur, target, 1, links, &next, &st);
            kfree(target);
            if (r < 0) return r;
        }
        cur = next;
        p = e;
    }
    *curp = cur;
    *stp = st;
    return 0;
}

int vfs_resolve_at(struct vnode start, const char *path, int follow, struct vnode *out,
                   struct vfs_stat *st) {
    int r = check_path(path);
    if (r < 0) return r;
    struct vnode base;
    if (path[0] != '/' && (r = start_vnode(start, &base)) < 0) return r;
    if (path[0] == '/') base = start;
    int links = 0;
    struct vfs_stat tmp;
    return walk(base, path, follow, &links, out, st ? st : &tmp);
}

static int resolve(const char *path, int follow, struct vnode *out, struct vfs_stat *st) {
    return vfs_resolve_at(CWD, path, follow, out, st);
}

/* Split `path` into its parent directory (resolved, following symlinks) and last component.
 * name is "" for "/" (or "//..."), else may be "." or "..". *trailing is set if the path
 * ended in '/'. start: where relative paths begin (a concrete directory). */
static int walk_parent_from(struct vnode start, const char *path, int *links, struct vnode *dir,
                            char *name, int *trailing) {
    int r = check_path(path);
    if (r < 0) return r;
    size_t n = strlen(path);
    size_t end = n;
    while (end > 1 && path[end - 1] == '/') end--;
    *trailing = end != n;
    if (end == 1 && path[0] == '/') { /* the root itself */
        name[0] = 0;
        *trailing = 0;
        return vn_root(dir);
    }
    size_t slash = end;
    while (slash > 0 && path[slash - 1] != '/') slash--;
    /* component is path[slash, end) */
    if (end - slash > VFS_NAME_MAX) return -VFS_ENAMETOOLONG;
    memcpy(name, path + slash, end - slash);
    name[end - slash] = 0;
    struct vfs_stat st;
    if (slash == 0) {
        *dir = start;
        if (!dir->m) return root_mount() ? -VFS_ENOENT : -VFS_ENODEV;
        if ((r = vn_stat(*dir, &st)) < 0) return r;
    } else {
        char *dp = kmalloc(slash + 1);
        if (!dp) return -VFS_ENOMEM;
        memcpy(dp, path, slash); /* keep the slash: "/x" -> "/", "a/b" -> "a/" */
        dp[slash] = 0;
        r = walk(start, dp, 1, links, dir, &st);
        kfree(dp);
        if (r < 0) return r;
    }
    if (!VFS_S_ISDIR(st.mode)) return -VFS_ENOTDIR;
    return 0;
}

static int check_rw(struct vnode v) { return v.m->read_only ? -VFS_EROFS : 0; }

/* Before looking a name up in directory dir (the last step of a namespace operation): the
 * caller needs search permission there. Fills *dst with the directory's attributes. */
static int dir_search(struct vnode dir, struct vfs_stat *dst) {
    int r = vn_stat(dir, dst);
    if (r < 0) return r;
    if (!VFS_S_ISDIR(dst->mode)) return -VFS_ENOTDIR;
    return perm_may(dst, MAY_EXEC);
}

/* Tell the filesystem who owns the inode the next create/mkdir/symlink makes in directory
 * dir (attributes dst), and adjust *mode (set-group-ID directories). */
static void new_owner(struct vnode dir, const struct vfs_stat *dst, int is_dir, uint32_t *mode) {
    uint32_t uid, gid;
    perm_new_inode(dst, is_dir, mode, &uid, &gid);
    if (dir.m->ops->set_creds) dir.m->ops->set_creds(dir.m, uid, gid);
}

/* Parent + last name for a namespace-changing operation. */
struct pathpart { struct vnode dir; int trailing; char name[VFS_NAME_MAX + 1]; };

static int get_parent(struct vnode start, const char *path, struct pathpart **out) {
    int r = check_path(path);
    if (r < 0) return r;
    struct vnode base = start;
    if (path[0] != '/' && (r = start_vnode(start, &base)) < 0) return r;
    struct pathpart *pp = kmalloc(sizeof *pp);
    if (!pp) return -VFS_ENOMEM;
    int links = 0;
    r = walk_parent_from(base, path, &links, &pp->dir, pp->name, &pp->trailing);
    if (r < 0) { kfree(pp); return r; }
    *out = pp;
    return 0;
}

/* ---- mounting -------------------------------------------------------------------- */

static struct vfs_mount *mount_slot(void) {
    for (int i = 0; i < VFS_MAX_MOUNTS; i++) if (!mounts[i].used) return &mounts[i];
    return 0;
}

/* Find (and pin) the directory a new mount will cover. "/" with no root mounted: the root
 * mount, nothing pinned. On success with !*is_root the caller owns a hold on *covered. */
static int mount_target(const char *path, struct vnode *covered, int *is_root) {
    *is_root = 0;
    covered->m = 0;
    covered->ino = 0;
    if (!path) return -VFS_EINVAL;
    if (!root_mount()) {
        if (strcmp(path, "/")) return -VFS_EINVAL; /* the root comes first */
        *is_root = 1;
        return 0;
    }
    struct vfs_stat st;
    int r = resolve(path, 1, covered, &st);
    if (r < 0) return r;
    if (!VFS_S_ISDIR(st.mode)) return -VFS_ENOTDIR;
    if (vfs_is_mountpoint(*covered)) return -VFS_EBUSY;
    return vn_hold(*covered);
}

static void mount_attach(struct vfs_mount *m, const char *path, int is_root, struct vnode covered) {
    m->used = 1;
    strlcpy(m->path, path, sizeof m->path);
    if (!is_root) {
        m->parent = covered.m;   /* the hold taken by mount_target now belongs to m */
        m->covered = covered.ino;
    }
    ns_changed();
}

int vfs_mount_special(const char *path, const struct vfs_fs_ops *ops, const char *fstype,
                      vfs_ino_t root) {
    struct vnode covered;
    int is_root, r = mount_target(path, &covered, &is_root);
    if (r < 0) return r;
    if (is_root) return -VFS_EINVAL; /* special filesystems are never the root */
    struct vfs_mount *m = mount_slot();
    if (!m) { vn_release(covered); return -VFS_EBUSY; }
    memset(m, 0, sizeof *m);
    m->ops = ops;
    m->root = root;
    strlcpy(m->fstype, fstype, sizeof m->fstype);
    mount_attach(m, path, 0, covered);
    return 0;
}

int vfs_mount(const char *devname, const char *path, unsigned flags) {
    return vfs_mount_type(devname, path, flags, 0);
}

int vfs_mount_type(const char *devname, const char *path, unsigned flags, const char *fstype) {
    if (!devname) return -VFS_EINVAL;
    struct block_device *dev = block_find(devname);
    if (!dev) return -VFS_ENXIO;
    if (vfs_mount_of_device(dev)) return -VFS_EBUSY;
    struct vnode covered;
    int is_root, r = mount_target(path, &covered, &is_root);
    if (r < 0) return r;
    const struct vfs_fstype *t = vfs_k36fs_type();
    if (fstype && (!strcmp(fstype, "vfat") || !strcmp(fstype, "fat") || !strcmp(fstype, "msdos")))
        t = vfs_fat_type();
    else if (fstype && *fstype && strcmp(fstype, "k36fs")) {
        if (!is_root) vn_release(covered);
        return -VFS_ENODEV;
    }
    struct vfs_mount *m = mount_slot();
    if (!m) r = -VFS_EBUSY;
    else if (t->probe(dev) < 0) r = -VFS_EINVAL;
    else {
        memset(m, 0, sizeof *m);
        r = t->mount(dev, flags, m);
        if (r < 0) memset(m, 0, sizeof *m);
    }
    if (r < 0) {
        if (!is_root) vn_release(covered);
        return r;
    }
    strlcpy(m->fstype, t->name, sizeof m->fstype);
    mount_attach(m, path, is_root, covered);

    struct vfs_statfs s;
    if (m->ops->statfs(m, &s) == 0) {
        if (s.journal_replayed)
            kprintf("vfs: journal: recovered %lu transaction%s\n", s.journal_replayed,
                    s.journal_replayed == 1 ? "" : "s");
        kprintf("vfs: mounted %s at %s (%s, label '%s'%s): %lu KiB free of %lu KiB, %lu free inodes\n",
                dev->name, m->path, t->name, s.label, m->read_only ? ", read-only" : "",
                s.free_blocks * (s.block_size / 1024), s.total_blocks * (s.block_size / 1024),
                s.free_inodes);
    } else {
        kprintf("vfs: mounted %s at %s (%s)\n", dev->name, m->path, t->name);
    }
    if (is_root) devfs_mount();
    return 0;
}

static int unmount_one(struct vfs_mount *m) {
    char name[16];
    strlcpy(name, m->dev ? m->dev->name : m->fstype, sizeof name);
    int r = m->ops->unmount ? m->ops->unmount(m) : 0;
    if (m->parent) vn_release((struct vnode){ m->parent, m->covered });
    /* The library releases the volume even if the final flush failed; forget it either way. */
    memset(m, 0, sizeof *m);
    ns_changed();
    if (r < 0) kprintf("vfs: unmount of %s reported: %s\n", name, vfs_strerror(r));
    else if (strcmp(name, "devfs")) kprintf("vfs: unmounted %s\n", name);
    return r;
}

/* Unmount the filesystem whose root is `path`. Busy while anything inside is open or is
 * some process's working directory, except the caller's own cwd (and the kernel context's),
 * which are reset to the root. Unmounting "/" first detaches an idle devfs from /dev. */
int vfs_umount(const char *path) {
    struct vnode v;
    struct vfs_stat st;
    if (!path) return -VFS_EINVAL;
    if (!root_mount()) return -VFS_EINVAL;
    int r = resolve(path, 1, &v, &st);
    if (r < 0) return r;
    if (v.ino != v.m->root) return -VFS_EINVAL;
    struct vfs_mount *m = v.m;
    struct io_ctx *ctx = io_ctx_current(), *kctx = io_ctx_kernel();
    int allowed = 0;
    struct vfs_mount *auto_children[VFS_MAX_MOUNTS];
    int nauto = 0;
    for (int i = 0; i < VFS_MAX_MOUNTS; i++) {
        struct vfs_mount *c = &mounts[i];
        if (!c->used || c->parent != m) continue;
        /* An idle devfs goes away with its parent; anything else must be unmounted first. */
        if (!m->parent && !strcmp(c->fstype, "devfs") && c->refs == 0) {
            auto_children[nauto++] = c;
            allowed++;  /* its hold on the covered directory */
        } else {
            return -VFS_EBUSY;
        }
    }
    if (ctx->cwd.m == m) allowed++;
    if (kctx != ctx && kctx->cwd.m == m) allowed++;
    if (m->refs > allowed) return -VFS_EBUSY;
    for (int i = 0; i < nauto; i++) unmount_one(auto_children[i]);
    if (ctx->cwd.m == m) { vn_release(ctx->cwd); ctx->cwd.m = 0; ctx->cwd_gen = 0; }
    if (kctx->cwd.m == m) { vn_release(kctx->cwd); kctx->cwd.m = 0; kctx->cwd_gen = 0; }
    return unmount_one(m);
}

/* ---- opening --------------------------------------------------------------------- */

int vfs_open_vnode(struct vnode v, const struct vfs_stat *st, int flags, struct file **out) {
    struct file *f = file_alloc(0, flags & ~(K_O_CREAT | K_O_EXCL | K_O_TRUNC | K_O_NOCTTY | K_O_CLOEXEC |
                                             VFS_O_KEXEC));
    if (!f) return -VFS_ENFILE;
    int r = vn_hold(v);
    if (r < 0) { file_put(f); return r; }
    f->vn = v;
    if (flags & K_O_PATH) {
        f->ops = &vfs_path_fops;
    } else {
        switch (st->mode & VFS_S_IFMT) {
        case VFS_S_IFDIR: f->ops = &vfs_dir_fops; break;
        case VFS_S_IFREG: f->ops = &vfs_reg_fops; break;
        case VFS_S_IFCHR: case VFS_S_IFBLK:
            f->rdev = st->rdev;
            r = dev_open(st->rdev, VFS_S_ISBLK(st->mode), f);
            break;
        case VFS_S_IFLNK: r = -VFS_ELOOP; break;
        default: r = -VFS_ENXIO; break;  /* FIFOs and sockets cannot be opened by name */
        }
    }
    if (r < 0) { file_put(f); return r; }
    *out = f;
    return 0;
}

int vfs_open_file(struct vnode start, const char *path, int flags, uint32_t mode,
                  struct file **out) {
    int acc = flags & VFS_O_ACCMODE, r;
    if (flags & K_O_PATH) flags &= K_O_PATH | K_O_CLOEXEC | K_O_DIRECTORY | K_O_NOFOLLOW;
    else if (acc == VFS_O_ACCMODE) return -VFS_EINVAL;
    if (!root_mount()) return -VFS_ENODEV;
    if ((r = check_path(path)) < 0) return r;
    struct vnode base = start;
    if (path[0] != '/' && (r = start_vnode(start, &base)) < 0) return r;
    struct vnode v = { 0, 0 };
    struct vfs_stat st;
    int created = 0;
    memset(&st, 0, sizeof st);
    if (flags & VFS_O_CREAT) {
        /* Follow a chain of symlinks at the last component by hand, so that creating through
         * a dangling symlink creates its target, like POSIX open(O_CREAT). */
        char *name = kmalloc(VFS_NAME_MAX + 1), *target = 0;
        if (!name) return -VFS_ENOMEM;
        int links = 0, trailing = 0;
        struct vnode dir = base;
        const char *p = path;
        for (;;) {
            r = walk_parent_from(dir, p, &links, &dir, name, &trailing);
            if (r < 0) break;
            if (!name[0] || is_dot(name) || is_dotdot(name)) { r = -VFS_EISDIR; break; }
            struct vfs_stat dst;
            if ((r = dir_search(dir, &dst)) < 0) break;
            r = vn_lookup(dir, name, &v);
            if (r == -VFS_ENOENT) {
                if (trailing) { r = -VFS_EISDIR; break; }
                if ((r = check_rw(dir)) < 0) break;
                if ((r = perm_dir_modify(&dst, 0)) < 0) break;
                uint32_t cmode = mode & 07777;
                new_owner(dir, &dst, 0, &cmode);
                v.m = dir.m;
                r = dir.m->ops->create(dir.m, dir.ino, name, cmode, &v.ino);
                if (r >= 0) { created = 1; ns_changed(); r = vn_stat(v, &st); }
                break;
            }
            if (r < 0) break;
            if (flags & VFS_O_EXCL) { r = -VFS_EEXIST; break; }
            if ((r = vn_stat(v, &st)) < 0) break;
            if (!VFS_S_ISLNK(st.mode)) break;
            if (flags & VFS_O_NOFOLLOW) { r = -VFS_ELOOP; break; }
            if (++links > VFS_SYMLOOP_MAX) { r = -VFS_ELOOP; break; }
            kfree(target);
            target = 0;
            if ((r = read_link_alloc(v, &target)) < 0) break;
            p = target; /* relative targets are relative to the link's directory: dir */
        }
        kfree(name);
        kfree(target);
        if (r < 0) return r;
        if (trailing && !VFS_S_ISDIR(st.mode)) return -VFS_ENOTDIR;
    } else {
        int links = 0;
        if ((r = walk(base, path, !(flags & VFS_O_NOFOLLOW), &links, &v, &st)) < 0) return r;
        if (VFS_S_ISLNK(st.mode) && !(flags & K_O_PATH)) return -VFS_ELOOP;
    }
    int is_dir = VFS_S_ISDIR(st.mode);
    if (!is_dir && (flags & VFS_O_DIRECTORY)) return -VFS_ENOTDIR;
    if (flags & K_O_PATH) return vfs_open_vnode(v, &st, flags, out);
    if (is_dir && (acc != VFS_O_RDONLY || (flags & VFS_O_TRUNC))) return -VFS_EISDIR;
    int is_dev = VFS_S_ISCHR(st.mode) || VFS_S_ISBLK(st.mode);
    if (!is_dev && (acc != VFS_O_RDONLY || (flags & VFS_O_TRUNC)) && (r = check_rw(v)) < 0) return r;
    if (!created) {
        /* The creator of a new file may open it whatever mode it asked for (POSIX). */
        int want = 0;
        if (acc != VFS_O_WRONLY && !(flags & VFS_O_KEXEC)) want |= MAY_READ;
        if (acc != VFS_O_RDONLY || (flags & VFS_O_TRUNC)) want |= MAY_WRITE;
        if ((r = perm_may(&st, want)) < 0) return r;
    }
    if ((flags & VFS_O_TRUNC) && VFS_S_ISREG(st.mode) && !created && st.size > 0) {
        if ((r = v.m->ops->truncate(v.m, v.ino, 0)) < 0) return r;
    }
    return vfs_open_vnode(v, &st, flags, out);
}

int vfs_dirfd_vnode(int dirfd, struct vnode *out) {
    if (dirfd == K_AT_FDCWD) return start_vnode(CWD, out);
    struct file *f = fd_get(dirfd);
    if (!f) return -VFS_EBADF;
    struct vfs_stat st;
    int r = f->vn.m ? vn_stat(f->vn, &st) : -VFS_ENOTDIR;
    if (r >= 0 && !VFS_S_ISDIR(st.mode)) r = -VFS_ENOTDIR;
    if (r >= 0) *out = f->vn;
    file_put(f);
    return r < 0 ? r : 0;
}

/* ---- path operations ------------------------------------------------------------- */

int vfs_mkdir_at(struct vnode start, const char *path, uint32_t perm) {
    struct pathpart *pp;
    int r = get_parent(start, path, &pp);
    if (r < 0) return r;
    struct vnode v;
    struct vfs_stat dst;
    uint32_t mode = perm & 07777;
    if (!pp->name[0] || is_dot(pp->name) || is_dotdot(pp->name)) r = -VFS_EEXIST;
    else if ((r = dir_search(pp->dir, &dst)) < 0) ;
    else if ((r = vn_lookup_raw(pp->dir, pp->name, &v)) == 0) r = -VFS_EEXIST;
    else if (r == -VFS_ENOENT && (r = check_rw(pp->dir)) == 0 && (r = perm_dir_modify(&dst, 0)) == 0) {
        new_owner(pp->dir, &dst, 1, &mode);
        r = pp->dir.m->ops->mkdir(pp->dir.m, pp->dir.ino, pp->name, mode, &v.ino);
    }
    kfree(pp);
    ns_changed();
    return r;
}

int vfs_rmdir_at(struct vnode start, const char *path) {
    struct pathpart *pp;
    int r = get_parent(start, path, &pp);
    if (r < 0) return r;
    struct vnode v;
    struct vfs_stat st, dst;
    if (!pp->name[0]) r = -VFS_EBUSY;
    else if (is_dot(pp->name)) r = -VFS_EINVAL;
    else if (is_dotdot(pp->name)) r = -VFS_ENOTEMPTY;
    else if ((r = dir_search(pp->dir, &dst)) < 0) ;
    else if ((r = vn_lookup_raw(pp->dir, pp->name, &v)) < 0) ;
    else if ((r = vn_stat(v, &st)) < 0) ;
    else if (!VFS_S_ISDIR(st.mode)) r = -VFS_ENOTDIR;
    else if ((r = perm_dir_modify(&dst, &st)) < 0) ;
    else if (mount_on(v)) r = -VFS_EBUSY;
    else if ((r = check_rw(v)) == 0) r = v.m->ops->rmdir(v.m, pp->dir.ino, pp->name);
    /* A directory that is open or someone's cwd may be removed (it is held: the library
     * keeps the inode until the last release), as on Linux. */
    kfree(pp);
    ns_changed();
    return r;
}

int vfs_unlink_at(struct vnode start, const char *path) {
    struct pathpart *pp;
    int r = get_parent(start, path, &pp);
    if (r < 0) return r;
    struct vnode v;
    struct vfs_stat st, dst;
    if (!pp->name[0] || is_dot(pp->name) || is_dotdot(pp->name)) r = -VFS_EISDIR;
    else if ((r = dir_search(pp->dir, &dst)) < 0) ;
    else if ((r = vn_lookup_raw(pp->dir, pp->name, &v)) < 0) ;
    else if ((r = vn_stat(v, &st)) < 0) ;
    else if (VFS_S_ISDIR(st.mode)) r = -VFS_EISDIR;
    else if (pp->trailing) r = -VFS_ENOTDIR;
    else if ((r = perm_dir_modify(&dst, &st)) < 0) ;
    else if (!pp->dir.m->ops->unlink) r = -VFS_EPERM;
    else if ((r = check_rw(v)) == 0) r = v.m->ops->unlink(v.m, pp->dir.ino, pp->name);
    /* An open file keeps its data until the last close (the inode is held, see vn_hold). */
    kfree(pp);
    ns_changed();
    return r;
}

/* 1 if `anc` is `v` or an ancestor of directory v (walking ".."), 0 if not. */
static int vn_is_ancestor(struct vnode anc, struct vnode v) {
    for (int depth = 0; depth < 4096; depth++) {
        if (vn_eq(anc, v)) return 1;
        struct vnode up;
        int r = vn_parent(v, &up);
        if (r < 0) return r;
        if (vn_eq(up, v)) return 0;
        v = up;
    }
    return -VFS_ELOOP;
}

int vfs_is_ancestor(const char *dir_path, const char *path) {
    struct vnode a, b;
    struct vfs_stat st;
    int r = resolve(dir_path, 1, &a, &st);
    if (r < 0) return r;
    if (!VFS_S_ISDIR(st.mode)) return 0;
    if ((r = resolve(path, 1, &b, &st)) < 0) return r;
    if (!VFS_S_ISDIR(st.mode)) return 0;
    return vn_is_ancestor(a, b);
}

int vfs_rename_at(struct vnode ostart, const char *oldpath, struct vnode nstart, const char *newpath) {
    struct pathpart *op, *np;
    int r = get_parent(ostart, oldpath, &op);
    if (r < 0) return r;
    if ((r = get_parent(nstart, newpath, &np)) < 0) { kfree(op); return r; }
    struct vnode ov, nv;
    struct vfs_stat ost, nst, odst, ndst;
    int new_exists = 0;
    if (!op->name[0] || !np->name[0]) { r = -VFS_EBUSY; goto out; }
    if (is_dot(op->name) || is_dotdot(op->name) || is_dot(np->name) || is_dotdot(np->name)) {
        r = -VFS_EINVAL; goto out;
    }
    if ((r = dir_search(op->dir, &odst)) < 0 || (r = dir_search(np->dir, &ndst)) < 0) goto out;
    if ((r = vn_lookup_raw(op->dir, op->name, &ov)) < 0) goto out;
    if ((r = vn_stat(ov, &ost)) < 0) goto out;
    if (op->dir.m != np->dir.m) { r = -VFS_EXDEV; goto out; }
    if (!ov.m->ops->rename) { r = -VFS_EPERM; goto out; }
    if ((r = check_rw(ov)) < 0) goto out;
    if (!VFS_S_ISDIR(ost.mode) && (op->trailing || np->trailing)) { r = -VFS_ENOTDIR; goto out; }
    if (mount_on(ov)) { r = -VFS_EBUSY; goto out; }
    r = vn_lookup_raw(np->dir, np->name, &nv);
    if (r == 0) new_exists = 1;
    else if (r != -VFS_ENOENT) goto out;
    if (new_exists) {
        if (vn_eq(ov, nv)) { r = 0; goto out; }   /* same file: POSIX says do nothing */
        if ((r = vn_stat(nv, &nst)) < 0) goto out;
        if (VFS_S_ISDIR(ost.mode) && !VFS_S_ISDIR(nst.mode)) { r = -VFS_ENOTDIR; goto out; }
        if (!VFS_S_ISDIR(ost.mode) && VFS_S_ISDIR(nst.mode)) { r = -VFS_EISDIR; goto out; }
        if (mount_on(nv)) { r = -VFS_EBUSY; goto out; }
    }
    /* Permission: remove from the old directory, add to (or replace in) the new one; a
     * directory moving to another parent must be writable itself (its ".." changes). */
    if ((r = perm_dir_modify(&odst, &ost)) < 0) goto out;
    if ((r = perm_dir_modify(&ndst, new_exists ? &nst : 0)) < 0) goto out;
    if (VFS_S_ISDIR(ost.mode) && !vn_eq(op->dir, np->dir) && (r = perm_may(&ost, MAY_WRITE)) < 0) goto out;
    if (VFS_S_ISDIR(ost.mode)) {
        /* Moving a directory below itself would detach a cycle from the tree. */
        r = vn_is_ancestor(ov, np->dir);
        if (r < 0) goto out;
        if (r) { r = -VFS_EINVAL; goto out; }
    }
    r = ov.m->ops->rename(ov.m, op->dir.ino, op->name, np->dir.ino, np->name);
out:
    kfree(op);
    kfree(np);
    ns_changed();
    return r;
}

int vfs_link_at(struct vnode ostart, const char *oldpath, struct vnode nstart, const char *newpath,
                int follow) {
    struct vnode ov;
    struct vfs_stat st;
    int r = vfs_resolve_at(ostart, oldpath, follow, &ov, &st); /* Linux linkat default: no follow */
    if (r < 0) return r;
    if (VFS_S_ISDIR(st.mode)) return -VFS_EPERM;
    struct pathpart *np;
    if ((r = get_parent(nstart, newpath, &np)) < 0) return r;
    struct vnode nv;
    struct vfs_stat ndst;
    if (!np->name[0] || is_dot(np->name) || is_dotdot(np->name)) r = -VFS_EEXIST;
    else if ((r = dir_search(np->dir, &ndst)) < 0) ;
    else if ((r = vn_lookup_raw(np->dir, np->name, &nv)) == 0) r = -VFS_EEXIST;
    else if (r != -VFS_ENOENT) ;
    else if (np->trailing) r = -VFS_ENOENT;
    else if (np->dir.m != ov.m) r = -VFS_EXDEV;
    else if ((r = perm_dir_modify(&ndst, 0)) < 0) ;
    else if ((r = perm_hardlink(&st)) < 0) ;
    else if (!ov.m->ops->link) r = -VFS_EPERM;
    else if ((r = check_rw(ov)) == 0) r = ov.m->ops->link(ov.m, np->dir.ino, np->name, ov.ino);
    kfree(np);
    ns_changed();
    return r;
}

int vfs_symlink_at(const char *target, struct vnode start, const char *linkpath) {
    int r = check_path(target);
    if (r < 0) return r;
    struct pathpart *np;
    if ((r = get_parent(start, linkpath, &np)) < 0) return r;
    struct vnode nv;
    struct vfs_stat ndst;
    uint32_t mode = 0777;
    if (!np->name[0] || is_dot(np->name) || is_dotdot(np->name)) r = -VFS_EEXIST;
    else if ((r = dir_search(np->dir, &ndst)) < 0) ;
    else if ((r = vn_lookup_raw(np->dir, np->name, &nv)) == 0) r = -VFS_EEXIST;
    else if (r != -VFS_ENOENT) ;
    else if (np->trailing) r = -VFS_ENOENT;
    else if (!np->dir.m->ops->symlink) r = -VFS_EPERM;
    else if ((r = check_rw(np->dir)) == 0 && (r = perm_dir_modify(&ndst, 0)) == 0) {
        new_owner(np->dir, &ndst, 0, &mode);
        r = np->dir.m->ops->symlink(np->dir.m, np->dir.ino, np->name, target);
    }
    kfree(np);
    ns_changed();
    return r;
}

int vfs_readlink_at(struct vnode start, const char *path, char *buf, size_t cap) {
    struct vnode v;
    struct vfs_stat st;
    int r = vfs_resolve_at(start, path, 0, &v, &st);
    if (r < 0) return r;
    if (!VFS_S_ISLNK(st.mode)) return -VFS_EINVAL;
    return v.m->ops->readlink(v.m, v.ino, buf, cap);
}

int vfs_chmod_vnode(struct vnode v, uint32_t perm) {
    struct vfs_stat st;
    int r = vn_stat(v, &st);
    if (r < 0) return r;
    if ((r = perm_chmod(&st, &perm)) < 0) return r;   /* owner or root; may drop S_ISGID */
    if (!v.m->ops->chmod) return -VFS_EPERM;
    if ((r = check_rw(v)) < 0) return r;
    return v.m->ops->chmod(v.m, v.ino, perm & 07777);
}

int vfs_chown_vnode(struct vnode v, uint32_t uid, uint32_t gid) {
    struct vfs_stat st;
    uint32_t kill;
    int r = vn_stat(v, &st);
    if (r < 0) return r;
    if ((r = perm_chown(&st, uid, gid, &kill)) < 0) return r;
    if (!v.m->ops->chown) return -VFS_EPERM;
    if ((r = check_rw(v)) < 0) return r;
    if (uid == 0xFFFFFFFFu && gid == 0xFFFFFFFFu) return 0;   /* nothing to change */
    if ((r = v.m->ops->chown(v.m, v.ino, uid, gid)) < 0) return r;
    /* Not atomic with the chown, but in the safe order: the bits only ever disappear. */
    if (kill && v.m->ops->chmod) r = v.m->ops->chmod(v.m, v.ino, st.mode & 07777 & ~kill);
    return r;
}

int vfs_utimens_vnode(struct vnode v, uint64_t atime_ns, uint64_t mtime_ns, int explicit_times) {
    struct vfs_stat st;
    int r = vn_stat(v, &st);
    if (r < 0) return r;
    /* Explicit times: owner or root (EPERM). "Now": also anyone who may write (EACCES). */
    if (explicit_times) r = perm_owner(&st);
    else if (perm_owner(&st) < 0) r = perm_may(&st, MAY_WRITE);
    if (r < 0) return r;
    if (!v.m->ops->utimens) return -VFS_EPERM;
    if ((r = check_rw(v)) < 0) return r;
    return v.m->ops->utimens(v.m, v.ino, atime_ns, mtime_ns);
}

int vfs_truncate_vnode(struct vnode v, uint64_t size) {
    struct vfs_stat st;
    int r = vn_stat(v, &st);
    if (r < 0) return r;
    if (VFS_S_ISDIR(st.mode)) return -VFS_EISDIR;
    if (!VFS_S_ISREG(st.mode)) return -VFS_EINVAL;
    if ((r = check_rw(v)) < 0) return r;
    if ((r = perm_may(&st, MAY_WRITE)) < 0) return r;
    return v.m->ops->truncate(v.m, v.ino, size);
}

int vfs_statfs_vnode(struct vnode v, struct vfs_statfs *out) {
    if (!v.m->ops->statfs) return -VFS_ENOSYS;
    return v.m->ops->statfs(v.m, out);
}

/* ---- working directory ----------------------------------------------------------- */

int vfs_chdir_vnode(struct vnode v) {
    struct vfs_stat st;
    int r = vn_stat(v, &st);
    if (r < 0) return r;
    if (!VFS_S_ISDIR(st.mode)) return -VFS_ENOTDIR;
    if ((r = perm_may(&st, MAY_EXEC)) < 0) return r;
    struct io_ctx *c = io_ctx_current();
    if ((r = vn_hold(v)) < 0) return r;
    if (c->cwd.m) vn_release(c->cwd);
    c->cwd = v;
    c->cwd_gen = 0;
    return 0;
}

/* Rebuild the cwd path by walking ".." and finding each directory's name in its parent:
 * the cwd is held as an inode, so renames of its ancestors never leave a stale string. A
 * removed cwd is no longer found in its parent: ENOENT, as on Linux. */
static int build_cwd(struct vnode cwd, char *out, size_t cap) {
    char *tmp = kmalloc(VFS_PATH_MAX);
    struct vfs_dirent *de = kmalloc(sizeof *de);
    if (!tmp || !de) { kfree(tmp); kfree(de); return -VFS_ENOMEM; }
    size_t pos = VFS_PATH_MAX - 1; /* build right to left */
    tmp[pos] = 0;
    struct vnode v = cwd;
    int r = 0;
    for (int depth = 0;; depth++) {
        /* At the root of a mount: continue from the directory it covers. */
        while (v.ino == v.m->root && v.m->parent) { v.ino = v.m->covered; v.m = v.m->parent; }
        if (v.ino == v.m->root) break;
        struct vnode up;
        if (depth > VFS_PATH_MAX / 2) { r = -VFS_ELOOP; break; }
        if ((r = vn_parent(v, &up)) < 0) break;
        uint64_t cookie = 0;
        int found = 0;
        while ((r = up.m->ops->readdir(up.m, up.ino, &cookie, de)) > 0) {
            if (de->ino == v.ino && !is_dot(de->name) && !is_dotdot(de->name)) { found = 1; break; }
        }
        if (r < 0) break;
        if (!found) { r = -VFS_ENOENT; break; }
        size_t n = strlen(de->name);
        if (n + 1 > pos) { r = -VFS_ENAMETOOLONG; break; }
        pos -= n;
        memcpy(tmp + pos, de->name, n);
        tmp[--pos] = '/';
        v = up;
    }
    if (r >= 0) {
        if (pos == VFS_PATH_MAX - 1) tmp[--pos] = '/';
        size_t len = VFS_PATH_MAX - 1 - pos;
        if (len + 1 > cap) r = -VFS_ERANGE;
        else { memcpy(out, tmp + pos, len + 1); r = (int)len; }
    }
    kfree(tmp);
    kfree(de);
    return r;
}

int vfs_getcwd(char *buf, size_t cap) {
    struct io_ctx *c = io_ctx_current();
    struct vnode cwd;
    int r = start_vnode(CWD, &cwd);
    if (r < 0) return r;
    if (!c->cwd_cache && !(c->cwd_cache = kmalloc(VFS_PATH_MAX))) return -VFS_ENOMEM;
    if (c->cwd_gen != vfs_ns_gen) {
        r = build_cwd(cwd, c->cwd_cache, VFS_PATH_MAX);
        if (r < 0) return r;
        c->cwd_gen = vfs_ns_gen;
    }
    size_t n = strlen(c->cwd_cache);
    if (n + 1 > cap) return -VFS_ERANGE;
    memcpy(buf, c->cwd_cache, n + 1);
    return (int)n;
}

/* ---- whole-filesystem operations ------------------------------------------------- */

int vfs_sync(void) {
    int r = 0;
    for (int i = 0; i < VFS_MAX_MOUNTS; i++)
        if (mounts[i].used && !mounts[i].read_only && mounts[i].ops->sync) {
            int e = mounts[i].ops->sync(&mounts[i]);
            if (e < 0 && !r) r = e;
        }
    return r;
}

/* ---- the path API on the current context (kernel shell, tests) -------------------- */

int vfs_stat(const char *path, struct vfs_stat *st) { struct vnode v; return resolve(path, 1, &v, st); }
int vfs_lstat(const char *path, struct vfs_stat *st) { struct vnode v; return resolve(path, 0, &v, st); }
int vfs_mkdir(const char *path, uint32_t perm) { return vfs_mkdir_at(CWD, path, perm); }
int vfs_rmdir(const char *path) { return vfs_rmdir_at(CWD, path); }
int vfs_unlink(const char *path) { return vfs_unlink_at(CWD, path); }
int vfs_rename(const char *o, const char *n) { return vfs_rename_at(CWD, o, CWD, n); }
int vfs_link(const char *o, const char *n) { return vfs_link_at(CWD, o, CWD, n, 0); }
int vfs_symlink(const char *target, const char *linkpath) { return vfs_symlink_at(target, CWD, linkpath); }
int vfs_readlink(const char *path, char *buf, size_t cap) { return vfs_readlink_at(CWD, path, buf, cap); }

int vfs_truncate(const char *path, uint64_t size) {
    struct vnode v;
    int r = resolve(path, 1, &v, 0);
    return r < 0 ? r : vfs_truncate_vnode(v, size);
}
int vfs_chmod(const char *path, uint32_t perm) {
    struct vnode v;
    int r = resolve(path, 1, &v, 0);
    return r < 0 ? r : vfs_chmod_vnode(v, perm);
}
int vfs_chdir(const char *path) {
    struct vnode v;
    int r = resolve(path, 1, &v, 0);
    return r < 0 ? r : vfs_chdir_vnode(v);
}
int vfs_statfs(const char *path, struct vfs_statfs *out) {
    struct vnode v;
    int r = resolve(path, 1, &v, 0);
    return r < 0 ? r : vfs_statfs_vnode(v, out);
}

/* ---- the descriptor API on the current context ------------------------------------ */

int vfs_open(const char *path, int flags, uint32_t perm) {
    struct file *f;
    int r = vfs_open_file(CWD, path, flags, perm, &f);
    if (r < 0) return r;
    r = fd_install(f, (flags & VFS_O_CLOEXEC) != 0);
    if (r < 0) file_put(f);
    return r;
}
int vfs_opendir(const char *path) { return vfs_open(path, VFS_O_RDONLY | VFS_O_DIRECTORY, 0); }
int vfs_close(int fd) { return fd_close(fd); }
int vfs_closedir(int fd) { return fd_close(fd); }

int vfs_dup(int fd) {
    struct file *f = fd_get(fd);
    if (!f) return -VFS_EBADF;
    int r = fd_install(f, 0);
    if (r < 0) file_put(f);
    return r;
}

static int64_t kernel_rw(int fd, void *buf, size_t len, int write, int64_t pos) {
    struct file *f = fd_get(fd);
    if (!f) return -VFS_EBADF;
    struct io_buf b = { buf, len, 0, 0 };
    int64_t r;
    if (pos >= 0) {
        uint64_t off = (uint64_t)pos;
        r = write ? file_write_at(f, &b, &off) : file_read_at(f, &b, &off);
    } else {
        r = write ? file_write_at(f, &b, 0) : file_read_at(f, &b, 0);
    }
    file_put(f);
    return r;
}
int64_t vfs_read(int fd, void *buf, size_t len) { return kernel_rw(fd, buf, len, 0, -1); }
int64_t vfs_write(int fd, const void *buf, size_t len) { return kernel_rw(fd, (void *)buf, len, 1, -1); }
int64_t vfs_pread(int fd, void *buf, size_t len, uint64_t off) {
    if (off > (uint64_t)INT64_MAX) return -VFS_EINVAL;
    return kernel_rw(fd, buf, len, 0, (int64_t)off);
}

int64_t vfs_lseek(int fd, int64_t off, int whence) {
    struct file *f = fd_get(fd);
    if (!f) return -VFS_EBADF;
    int64_t r = f->ops->lseek ? f->ops->lseek(f, off, whence) : -VFS_ESPIPE;
    file_put(f);
    return r;
}

int vfs_fstat(int fd, struct vfs_stat *st) {
    struct file *f = fd_get(fd);
    if (!f) return -VFS_EBADF;
    int r = file_stat(f, st);
    file_put(f);
    return r;
}

int vfs_ftruncate(int fd, uint64_t size) {
    struct file *f = fd_get(fd);
    if (!f) return -VFS_EBADF;
    int r;
    if (!file_writable(f)) r = -VFS_EBADF;
    else if (!f->ops->truncate) r = f->ops == &vfs_dir_fops ? -VFS_EISDIR : -VFS_EINVAL;
    else r = f->ops->truncate(f, size);
    file_put(f);
    return r;
}

int vfs_readdir(int fd, struct vfs_dirent *out) {
    struct file *f = fd_get(fd);
    if (!f) return -VFS_EBADF;
    int r = f->ops->readdir ? f->ops->readdir(f, out) : -VFS_ENOTDIR;
    file_put(f);
    return r;
}
