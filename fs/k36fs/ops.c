/* K36FS - namespace operations (the inode-level API of k36fs.h).
 *
 * Each call is one handle, hence atomic after a crash. Deleting the last link of a file is
 * two steps: the first handle removes the name and parks the inode on the orphan list; the
 * blocks are then freed by further handles (kfs_evict). If a crash interrupts the second
 * part, mount finishes it from the orphan list, so the name vanishes atomically and space is
 * never leaked.
 */
#include "kfs_internal.h"

/* ---------------------------------------------------------------- open-file holds */

static struct kfs_hold *hold_find(struct kfs_fs *fs, kfs_ino_t ino) {
    for (uint32_t i = 0; i < fs->nholds; i++) if (fs->holds[i].ino == ino) return &fs->holds[i];
    return 0;
}

int kfs_inode_hold(struct kfs_fs *fs, kfs_ino_t ino) {
    struct kfs_iref ir;
    int e = kfs_iget(fs, ino, &ir);
    if (e < 0) return e;
    kfs_iput(fs, &ir);
    struct kfs_hold *h = hold_find(fs, ino);
    if (h) { h->count++; return 0; }
    if (fs->nholds == fs->cap_holds) {
        uint32_t nc = fs->cap_holds ? fs->cap_holds * 2 : 16;
        struct kfs_hold *n = kfs_malloc(sizeof(*n) * nc);
        if (!n) return KFS_ENOMEM;
        if (fs->nholds) memcpy(n, fs->holds, sizeof(*n) * fs->nholds);
        kfs_free(fs->holds);
        fs->holds = n;
        fs->cap_holds = nc;
    }
    fs->holds[fs->nholds].ino = ino;
    fs->holds[fs->nholds++].count = 1;
    return 0;
}

/* The last name of `ino` is gone: free it now unless the VFS still has it open. */
static int unlinked(struct kfs_fs *fs, kfs_ino_t ino) {
    return hold_find(fs, ino) ? 0 : kfs_evict(fs, ino);
}

static int evict_if_dead(struct kfs_fs *fs, kfs_ino_t ino) {
    struct kfs_iref ir;
    int e = kfs_iget(fs, ino, &ir);
    if (e < 0) return e == KFS_ENOENT ? 0 : e;
    int dead = ir.di->nlink == 0;
    kfs_iput(fs, &ir);
    return dead && !fs->rdonly && !fs->error ? kfs_evict(fs, ino) : 0;
}

int kfs_inode_release(struct kfs_fs *fs, kfs_ino_t ino) {
    struct kfs_hold *h = hold_find(fs, ino);
    if (!h) return KFS_EINVAL;
    if (--h->count) return 0;
    *h = fs->holds[--fs->nholds];
    return evict_if_dead(fs, ino);
}

/* kfs_unmount: free inodes still held after their last name went away. */
int kfs_release_all_holds(struct kfs_fs *fs) {
    int r = 0;
    while (fs->nholds) {
        kfs_ino_t ino = fs->holds[--fs->nholds].ino;
        int e = evict_if_dead(fs, ino);
        if (e < 0 && !r) r = e;
    }
    kfs_free(fs->holds);
    fs->holds = 0;
    fs->cap_holds = 0;
    return r;
}

int kfs_check_name(const char *name, size_t *len) {
    if (!name) return KFS_EINVAL;
    size_t n = strnlen(name, KFS_NAME_MAX + 1);
    if (n == 0) return KFS_EINVAL;
    if (n > KFS_NAME_MAX) return KFS_ENAMETOOLONG;
    for (size_t i = 0; i < n; i++) if (name[i] == '/') return KFS_EINVAL;
    *len = n;
    return 0;
}

static int is_dot(const char *name, size_t len) {
    return (len == 1 && name[0] == '.') || (len == 2 && name[0] == '.' && name[1] == '.');
}

static int is_dir(const struct kfs_dinode *di) { return (di->mode & KFS_S_IFMT) == KFS_S_IFDIR; }

/* An entry pointing at a free inode is corruption, not "no such file". */
static int iget_entry(struct kfs_fs *fs, kfs_ino_t ino, struct kfs_iref *ir) {
    int e = kfs_iget(fs, ino, ir);
    return e == KFS_ENOENT ? KFS_ECORRUPT : e;
}

static int get_dir(struct kfs_fs *fs, kfs_ino_t ino, struct kfs_iref *ir) {
    int e = kfs_iget(fs, ino, ir);
    if (e < 0) return e;
    if (!is_dir(ir->di)) { kfs_iput(fs, ir); return KFS_ENOTDIR; }
    return 0;
}

static int ro_check(struct kfs_fs *fs) {
    if (fs->error) return fs->error;
    if (fs->rdonly) return KFS_EROFS;
    return 0;
}

void kfs_set_clock(struct kfs_fs *fs, uint64_t (*now_ns)(void)) { fs->clock = now_ns; }

int kfs_lookup(struct kfs_fs *fs, kfs_ino_t dir, const char *name, kfs_ino_t *out) {
    size_t len;
    int e = kfs_check_name(name, &len);
    if (e < 0) return e;
    struct kfs_iref d;
    if ((e = get_dir(fs, dir, &d)) < 0) return e;
    if (len == 1 && name[0] == '.') *out = dir;
    else if (len == 2 && name[0] == '.' && name[1] == '.') *out = d.di->parent;
    else e = kfs_dir_lookup(fs, &d, name, len, out, 0);
    kfs_iput(fs, &d);
    return e;
}

int kfs_stat(struct kfs_fs *fs, kfs_ino_t ino, struct kfs_stat *st) {
    struct kfs_iref ir;
    int e = kfs_iget(fs, ino, &ir);
    if (e < 0) return e;
    const struct kfs_dinode *di = ir.di;
    st->ino = ino;
    st->mode = di->mode;
    st->nlink = di->nlink;
    st->uid = di->uid;
    st->gid = di->gid;
    st->size = di->size;
    st->blocks = di->blocks;
    st->atime_ns = di->atime_ns;
    st->mtime_ns = di->mtime_ns;
    st->ctime_ns = di->ctime_ns;
    st->crtime_ns = di->crtime_ns;
    kfs_iput(fs, &ir);
    return 0;
}

int kfs_chmod(struct kfs_fs *fs, kfs_ino_t ino, uint32_t perm) {
    int e = ro_check(fs);
    if (e < 0) return e;
    if ((e = kfs_tx_begin(fs, 8)) < 0) return e;
    struct kfs_iref ir;
    if ((e = kfs_iget(fs, ino, &ir)) == 0) {
        if ((e = kfs_idirty(fs, &ir)) == 0) {
            ir.di->mode = (uint16_t)((ir.di->mode & KFS_S_IFMT) | (perm & 07777));
            ir.di->ctime_ns = kfs_now(fs);
        }
        kfs_iput(fs, &ir);
    }
    return kfs_tx_end(fs, e);
}

void kfs_set_creds(struct kfs_fs *fs, uint32_t uid, uint32_t gid) {
    fs->cr_uid = uid;
    fs->cr_gid = gid;
}

int kfs_chown(struct kfs_fs *fs, kfs_ino_t ino, uint32_t uid, uint32_t gid) {
    int e = ro_check(fs);
    if (e < 0) return e;
    if ((e = kfs_tx_begin(fs, 8)) < 0) return e;
    struct kfs_iref ir;
    if ((e = kfs_iget(fs, ino, &ir)) == 0) {
        if ((e = kfs_idirty(fs, &ir)) == 0) {
            if (uid != KFS_ID_KEEP) ir.di->uid = uid;
            if (gid != KFS_ID_KEEP) ir.di->gid = gid;
            ir.di->ctime_ns = kfs_now(fs);
        }
        kfs_iput(fs, &ir);
    }
    return kfs_tx_end(fs, e);
}

int kfs_utimens(struct kfs_fs *fs, kfs_ino_t ino, uint64_t atime_ns, uint64_t mtime_ns) {
    int e = ro_check(fs);
    if (e < 0) return e;
    if ((e = kfs_tx_begin(fs, 8)) < 0) return e;
    struct kfs_iref ir;
    if ((e = kfs_iget(fs, ino, &ir)) == 0) {
        if ((e = kfs_idirty(fs, &ir)) == 0) {
            if (atime_ns != KFS_TIME_KEEP) ir.di->atime_ns = atime_ns;
            if (mtime_ns != KFS_TIME_KEEP) ir.di->mtime_ns = mtime_ns;
            ir.di->ctime_ns = kfs_now(fs);
        }
        kfs_iput(fs, &ir);
    }
    return kfs_tx_end(fs, e);
}

static void touch_dir(struct kfs_fs *fs, struct kfs_iref *d) {
    d->di->mtime_ns = d->di->ctime_ns = kfs_now(fs);
}

/* create / mkdir / symlink */
static int make_node(struct kfs_fs *fs, kfs_ino_t dir, const char *name, uint32_t mode,
                     const char *target, kfs_ino_t *out) {
    size_t len, tlen = 0;
    int e = ro_check(fs);
    if (e < 0) return e;
    if ((e = kfs_check_name(name, &len)) < 0) return e;
    if (target) {
        tlen = strnlen(target, KFS_SYMLINK_MAX + 1);
        if (tlen == 0) return KFS_EINVAL;
        if (tlen > KFS_SYMLINK_MAX) return KFS_ENAMETOOLONG;
    }
    if ((e = kfs_tx_begin(fs, KFS_CREDITS_NS)) < 0) return e;
    struct kfs_iref d, n;
    n.b = 0;
    kfs_ino_t ino = 0, existing;
    if ((e = get_dir(fs, dir, &d)) < 0) return kfs_tx_end(fs, e);
    uint32_t t = mode & KFS_S_IFMT;
    if (d.di->nlink == 0) e = KFS_ENOENT;                         /* directory was removed */
    else if (is_dot(name, len)) e = KFS_EEXIST;
    else if ((e = kfs_dir_lookup(fs, &d, name, len, &existing, 0)) == 0) e = KFS_EEXIST;
    else if (e == KFS_ENOENT) e = 0;
    if (e == 0 && t == KFS_S_IFDIR && d.di->nlink >= KFS_LINK_MAX) e = KFS_EMLINK;
    if (e == 0) e = kfs_ialloc(fs, dir, t == KFS_S_IFDIR, &ino);
    if (e == 0) e = kfs_inode_init(fs, ino, mode, &n);
    if (e == 0) {
        n.di->uid = fs->cr_uid;               /* owner set by kfs_set_creds (default 0:0) */
        n.di->gid = fs->cr_gid;
        n.di->nlink = t == KFS_S_IFDIR ? 2 : 1;
        if (t == KFS_S_IFDIR) {
            n.di->parent = dir;
            e = kfs_dir_init(fs, &n);
            if (e == 0 && (e = kfs_idirty(fs, &d)) == 0) d.di->nlink++;
        } else if (t == KFS_S_IFLNK) {
            n.di->size = tlen;
            if (tlen <= KFS_INLINE_MAX) {
                n.di->iflags |= KFS_IFL_INLINE;
                memset(n.di->data, 0, sizeof n.di->data);
                memcpy(n.di->data, target, tlen);
            } else {
                /* Long target: one journalled, checksummed block mapped at logical 0. */
                uint64_t p;
                uint32_t got;
                struct kfs_buf *sb;
                if ((e = kfs_alloc_map(fs, &n, 0, 1, &p, &got)) == 0 &&
                    (e = kfs_bnew(fs, p, KFS_BT_SYMLINK, ino, &sb)) == 0) {
                    memcpy(sb->data + 32, target, tlen);
                    kfs_brelse(fs, sb);
                }
            }
        }
    }
    if (e == 0) e = kfs_dir_add(fs, &d, name, len, ino, kfs_mode_ftype(mode));
    if (e == 0 && (e = kfs_idirty(fs, &d)) == 0) touch_dir(fs, &d);
    kfs_iput(fs, &n);
    kfs_iput(fs, &d);
    if ((e = kfs_tx_end(fs, e)) < 0) return e;
    if (out) *out = ino;
    return 0;
}

int kfs_create(struct kfs_fs *fs, kfs_ino_t dir, const char *name, uint32_t perm, kfs_ino_t *out) {
    return make_node(fs, dir, name, KFS_S_IFREG | (perm & 07777), 0, out);
}

int kfs_mkdir(struct kfs_fs *fs, kfs_ino_t dir, const char *name, uint32_t perm, kfs_ino_t *out) {
    return make_node(fs, dir, name, KFS_S_IFDIR | (perm & 07777), 0, out);
}

int kfs_symlink(struct kfs_fs *fs, kfs_ino_t dir, const char *name, const char *target, kfs_ino_t *out) {
    if (!target) return KFS_EINVAL;
    return make_node(fs, dir, name, KFS_S_IFLNK | 0777u, target, out);
}

int kfs_readlink(struct kfs_fs *fs, kfs_ino_t ino, char *buf, size_t cap) {
    struct kfs_iref ir;
    int e = kfs_iget(fs, ino, &ir);
    if (e < 0) return e;
    if ((ir.di->mode & KFS_S_IFMT) != KFS_S_IFLNK) { kfs_iput(fs, &ir); return KFS_EINVAL; }
    uint64_t len = ir.di->size;
    if (len == 0 || len > KFS_SYMLINK_MAX) { kfs_iput(fs, &ir); return KFS_ECORRUPT; }
    size_t n = cap ? (len < cap - 1 ? (size_t)len : cap - 1) : 0;
    if (ir.di->iflags & KFS_IFL_INLINE) {
        if (n) memcpy(buf, ir.di->data, n);
    } else {
        uint64_t p;
        struct kfs_buf *sb;
        if ((e = kfs_dir_map(fs, &ir, 0, &p)) == 0 &&
            (e = kfs_bread(fs, p, KFS_BT_SYMLINK, ino, &sb)) == 0) {
            if (n) memcpy(buf, sb->data + 32, n);
            kfs_brelse(fs, sb);
        }
    }
    kfs_iput(fs, &ir);
    if (e < 0) return e;
    if (cap) buf[n] = 0;
    return (int)n;
}

int kfs_link(struct kfs_fs *fs, kfs_ino_t dir, const char *name, kfs_ino_t target) {
    size_t len;
    int e = ro_check(fs);
    if (e < 0) return e;
    if ((e = kfs_check_name(name, &len)) < 0) return e;
    if ((e = kfs_tx_begin(fs, KFS_CREDITS_NS)) < 0) return e;
    struct kfs_iref d, t;
    t.b = 0;
    kfs_ino_t existing;
    if ((e = get_dir(fs, dir, &d)) < 0) return kfs_tx_end(fs, e);
    if ((e = kfs_iget(fs, target, &t)) == 0) {
        if (is_dir(t.di)) e = KFS_EPERM;
        else if (t.di->nlink == 0) e = KFS_ENOENT;
        else if (t.di->nlink >= KFS_LINK_MAX) e = KFS_EMLINK;
        else if (d.di->nlink == 0) e = KFS_ENOENT;
        else if (is_dot(name, len)) e = KFS_EEXIST;
        else if ((e = kfs_dir_lookup(fs, &d, name, len, &existing, 0)) == 0) e = KFS_EEXIST;
        else if (e == KFS_ENOENT) e = 0;
    }
    if (e == 0) e = kfs_dir_add(fs, &d, name, len, target, kfs_mode_ftype(t.di->mode));
    if (e == 0 && (e = kfs_idirty(fs, &t)) == 0) { t.di->nlink++; t.di->ctime_ns = kfs_now(fs); }
    if (e == 0 && (e = kfs_idirty(fs, &d)) == 0) touch_dir(fs, &d);
    kfs_iput(fs, &t);
    kfs_iput(fs, &d);
    return kfs_tx_end(fs, e);
}

/* Drop one link of `ir` (already removed from its directory). For directories the caller
 * has already checked emptiness; their "." and the parent's ".." go too. */
static int drop_link(struct kfs_fs *fs, struct kfs_iref *ir, struct kfs_iref *parent, int *dead) {
    int e = kfs_idirty(fs, ir);
    if (e < 0) return e;
    ir->di->ctime_ns = kfs_now(fs);
    if (is_dir(ir->di)) {
        ir->di->nlink = 0;
        if ((e = kfs_idirty(fs, parent)) < 0) return e;
        if (parent->di->nlink > 2) parent->di->nlink--;
    } else if (ir->di->nlink > 0) {
        ir->di->nlink--;
    }
    *dead = ir->di->nlink == 0;
    if (*dead) return kfs_orphan_add(fs, ir);
    return 0;
}

static int remove_entry(struct kfs_fs *fs, kfs_ino_t dir, const char *name, int want_dir) {
    size_t len;
    int e = ro_check(fs), dead = 0;
    if (e < 0) return e;
    if ((e = kfs_check_name(name, &len)) < 0) return e;
    if (is_dot(name, len)) return want_dir ? (len == 1 ? KFS_EINVAL : KFS_ENOTEMPTY) : KFS_EISDIR;
    if ((e = kfs_tx_begin(fs, KFS_CREDITS_NS)) < 0) return e;
    struct kfs_iref d, t;
    t.b = 0;
    kfs_ino_t ino = 0;
    if ((e = get_dir(fs, dir, &d)) < 0) return kfs_tx_end(fs, e);
    if ((e = kfs_dir_lookup(fs, &d, name, len, &ino, 0)) == 0 && (e = iget_entry(fs, ino, &t)) == 0) {
        if (want_dir && !is_dir(t.di)) e = KFS_ENOTDIR;
        else if (!want_dir && is_dir(t.di)) e = KFS_EISDIR;
        else if (want_dir) {
            uint64_t n;
            if ((e = kfs_dir_nentries(fs, &t, &n)) == 0 && n) e = KFS_ENOTEMPTY;
        }
    }
    if (e == 0) e = kfs_dir_remove(fs, &d, name, len);
    if (e == 0) e = drop_link(fs, &t, &d, &dead);
    if (e == 0 && (e = kfs_idirty(fs, &d)) == 0) touch_dir(fs, &d);
    kfs_iput(fs, &t);
    kfs_iput(fs, &d);
    if ((e = kfs_tx_end(fs, e)) < 0) return e;
    return dead ? unlinked(fs, ino) : 0;
}

int kfs_unlink(struct kfs_fs *fs, kfs_ino_t dir, const char *name) { return remove_entry(fs, dir, name, 0); }
int kfs_rmdir(struct kfs_fs *fs, kfs_ino_t dir, const char *name) { return remove_entry(fs, dir, name, 1); }

/* Is `anc` an ancestor of (or equal to) `ino`? Walks ".." pointers up to the root. */
static int is_ancestor(struct kfs_fs *fs, kfs_ino_t anc, kfs_ino_t ino, int *res) {
    *res = 0;
    for (uint64_t guard = 0; guard <= fs->inode_count; guard++) {
        if (ino == anc) { *res = 1; return 0; }
        if (ino == KFS_ROOT_INO) return 0;
        struct kfs_iref ir;
        int e = iget_entry(fs, ino, &ir);
        if (e < 0) return e;
        kfs_ino_t up = ir.di->parent;
        int d = is_dir(ir.di);
        kfs_iput(fs, &ir);
        if (!d) return KFS_ECORRUPT;
        ino = up;
    }
    return KFS_ECORRUPT;   /* cycle */
}

int kfs_rename(struct kfs_fs *fs, kfs_ino_t old_dir, const char *old_name,
               kfs_ino_t new_dir, const char *new_name) {
    size_t olen, nlen;
    int e = ro_check(fs), dead = 0;
    if (e < 0) return e;
    if ((e = kfs_check_name(old_name, &olen)) < 0 || (e = kfs_check_name(new_name, &nlen)) < 0) return e;
    if (is_dot(old_name, olen) || is_dot(new_name, nlen)) return KFS_EINVAL;
    if ((e = kfs_tx_begin(fs, KFS_CREDITS_NS)) < 0) return e;
    struct kfs_iref od, nd, src, dst;
    od.b = nd.b = src.b = dst.b = 0;
    kfs_ino_t sino = 0, dino = 0;
    int have_dst = 0;
    if ((e = get_dir(fs, old_dir, &od)) < 0) goto out;
    if ((e = get_dir(fs, new_dir, &nd)) < 0) goto out;
    if ((e = kfs_dir_lookup(fs, &od, old_name, olen, &sino, 0)) < 0) goto out;
    if ((e = iget_entry(fs, sino, &src)) < 0) goto out;
    e = kfs_dir_lookup(fs, &nd, new_name, nlen, &dino, 0);
    if (e == 0) have_dst = 1;
    else if (e != KFS_ENOENT) goto out;
    e = 0;
    if (have_dst && dino == sino) goto out;          /* same inode: POSIX says do nothing */
    if (nd.di->nlink == 0) { e = KFS_ENOENT; goto out; }
    int sdir = is_dir(src.di);
    if (sdir && old_dir != new_dir) {
        int anc;
        if ((e = is_ancestor(fs, sino, new_dir, &anc)) < 0) goto out;
        if (anc) { e = KFS_EINVAL; goto out; }       /* would move a directory into itself */
        if (nd.di->nlink >= KFS_LINK_MAX && !have_dst) { e = KFS_EMLINK; goto out; }
    }
    if (have_dst) {
        if ((e = iget_entry(fs, dino, &dst)) < 0) goto out;
        if (sdir && !is_dir(dst.di)) { e = KFS_ENOTDIR; goto out; }
        if (!sdir && is_dir(dst.di)) { e = KFS_EISDIR; goto out; }
        if (sdir) {
            uint64_t n;
            if ((e = kfs_dir_nentries(fs, &dst, &n)) < 0) goto out;
            if (n) { e = KFS_ENOTEMPTY; goto out; }
        }
        if ((e = kfs_dir_retarget(fs, &nd, new_name, nlen, sino, kfs_mode_ftype(src.di->mode))) < 0) goto out;
        if ((e = drop_link(fs, &dst, &nd, &dead)) < 0) goto out;
    } else {
        if ((e = kfs_dir_add(fs, &nd, new_name, nlen, sino, kfs_mode_ftype(src.di->mode))) < 0) goto out;
    }
    /* od and nd may be the same inode, even the same buffer: re-dirty through each ref. */
    if ((e = kfs_dir_remove(fs, &od, old_name, olen)) < 0) goto out;
    if (sdir && old_dir != new_dir) {
        if ((e = kfs_idirty(fs, &src)) < 0 || (e = kfs_idirty(fs, &od)) < 0 ||
            (e = kfs_idirty(fs, &nd)) < 0) goto out;
        src.di->parent = new_dir;
        od.di->nlink--;
        nd.di->nlink++;
    }
    if ((e = kfs_idirty(fs, &src)) < 0 || (e = kfs_idirty(fs, &od)) < 0 || (e = kfs_idirty(fs, &nd)) < 0)
        goto out;
    src.di->ctime_ns = kfs_now(fs);
    touch_dir(fs, &od);
    touch_dir(fs, &nd);
out:
    kfs_iput(fs, &dst);
    kfs_iput(fs, &src);
    kfs_iput(fs, &nd);
    kfs_iput(fs, &od);
    if ((e = kfs_tx_end(fs, e)) < 0) return e;
    return dead ? unlinked(fs, dino) : 0;
}

int kfs_readdir(struct kfs_fs *fs, kfs_ino_t dir, uint64_t *cookie, struct kfs_dirent *out) {
    struct kfs_iref d;
    int e = get_dir(fs, dir, &d);
    if (e < 0) return e;
    if (*cookie < 2) {
        out->ino = *cookie == 0 ? dir : d.di->parent;
        out->mode = KFS_S_IFDIR;
        out->name_len = (uint16_t)(*cookie + 1);
        out->name[0] = '.';
        out->name[1] = *cookie ? '.' : 0;
        out->name[2] = 0;
        (*cookie)++;
        kfs_iput(fs, &d);
        return 1;
    }
    static const uint32_t ft_mode[4] = { 0, KFS_S_IFREG, KFS_S_IFDIR, KFS_S_IFLNK };
    struct kfs_dentry_out *de = kfs_malloc(sizeof(*de));
    if (!de) { kfs_iput(fs, &d); return KFS_ENOMEM; }
    uint64_t h = *cookie == 2 ? 0 : *cookie - 3 + 1;
    e = h >= (1ull << KFS_HASH_BITS) ? 0 : kfs_dir_next(fs, &d, h, de);
    if (e == 1) {
        out->ino = de->ino;
        out->mode = ft_mode[de->ftype & 3];
        out->name_len = de->name_len;
        memcpy(out->name, de->name, (size_t)de->name_len + 1);
        *cookie = de->hash + 3;
    }
    kfs_free(de);
    kfs_iput(fs, &d);
    return e;
}

const char *kfs_strerror(int err) {
    switch (err) {
    case 0:                return "success";
    case KFS_EPERM:        return "operation not permitted";
    case KFS_ENOENT:       return "no such file or directory";
    case KFS_EIO:          return "I/O error";
    case KFS_ENOMEM:       return "out of memory";
    case KFS_EEXIST:       return "file exists";
    case KFS_ENOTDIR:      return "not a directory";
    case KFS_EISDIR:       return "is a directory";
    case KFS_EINVAL:       return "invalid argument";
    case KFS_EFBIG:        return "file too large";
    case KFS_ENOSPC:       return "no space left on device";
    case KFS_EROFS:        return "read-only filesystem";
    case KFS_EMLINK:       return "too many links";
    case KFS_ENAMETOOLONG: return "name too long";
    case KFS_ENOTEMPTY:    return "directory not empty";
    case KFS_ECORRUPT:     return "filesystem metadata corrupt";
    case KFS_EBADFS:       return "not a K36FS volume or unsupported features";
    default:               return "unknown error";
    }
}
