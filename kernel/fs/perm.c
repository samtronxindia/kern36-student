/* UNIX permissions: every "may this process do that to this file" decision of the kernel.
 * (Milestone 4. The interface and the summary of each rule are in <kernel/perm.h>; the
 * student-level explanation is docs/security.md, section "Permission checks".)
 *
 * The mode of a file holds 12 permission bits:
 *
 *      04000 set-user-ID   02000 set-group-ID   01000 sticky
 *      0400 r  0200 w  0100 x     owner ("user")
 *      0040 r  0020 w  0010 x     group
 *      0004 r  0002 w  0001 x     other
 *
 * For a directory, r = list the names (readdir), w = create/remove/rename entries (needs x
 * too), x = "search": pass through it in a path or look a name up in it.
 *
 * The check (perm_check) picks ONE class - owner if the caller's effective uid owns the file,
 * else group if the file's group is one of the caller's groups, else other - and requires
 * every requested bit in that class. The classes are NOT tried one after the other: a file
 * with mode 0077 cannot be read by its owner even though "other" may read it.
 *
 * Root (effective uid 0) skips the read and write checks and may search any directory, but
 * may execute a regular file only if some x bit is set (so root does not run data files by
 * accident). There are no capabilities: uid 0 is all-powerful, everyone else is not.
 *
 * Who calls what (all in kernel/fs/ unless noted):
 *   path walk (vfs.c walk_loop)       MAY_EXEC on every directory passed through
 *   open (vfs.c vfs_open_file)        MAY_READ / MAY_WRITE per access mode, MAY_WRITE for
 *                                     O_TRUNC; none for O_PATH or a file it just created
 *   create/mkdir/symlink/link/unlink/
 *   rmdir/rename                      perm_dir_modify on the parent(s) (+ sticky rule)
 *   chmod / chown / utimensat         perm_chmod / perm_chown / perm_owner (sys_path.c)
 *   execve (kernel/proc/exec.c)       MAY_EXEC on the file
 *   access/faccessat (sys_path.c)     perm_use_real_ids + perm_may
 *   mount, umount, settime, reboot    perm_root
 */
#include <kernel/perm.h>
#include <kernel/proc.h>

static const struct cred *real_override;   /* non-NULL while access() runs */
static struct cred real_cred;

const struct cred *perm_cred(void) {
    return real_override ? real_override : cred_current();
}

void perm_use_real_ids(int on) {
    if (on) {
        real_cred = *cred_current();
        real_cred.euid = real_cred.uid;     /* the check below looks at euid/egid only */
        real_cred.egid = real_cred.gid;
        real_override = &real_cred;
    } else {
        real_override = 0;
    }
}

int perm_check(const struct cred *c, const struct vfs_stat *st, int mask) {
    uint32_t mode = st->mode;
    mask &= MAY_READ | MAY_WRITE | MAY_EXEC;
    if (c->euid == 0) {
        /* Root: everything except executing a file that nobody may execute. */
        if (!(mask & MAY_EXEC) || VFS_S_ISDIR(mode) || (mode & 0111)) return 0;
        return -VFS_EACCES;
    }
    uint32_t bits;
    if (c->euid == st->uid) bits = (mode >> 6) & 7;            /* owner class */
    else if (cred_in_group(c, st->gid)) bits = (mode >> 3) & 7; /* group class */
    else bits = mode & 7;                                       /* other class */
    return ((uint32_t)mask & ~bits) ? -VFS_EACCES : 0;
}

int perm_may(const struct vfs_stat *st, int mask) { return perm_check(perm_cred(), st, mask); }

int perm_owner(const struct vfs_stat *st) {
    const struct cred *c = perm_cred();
    return c->euid == 0 || c->euid == st->uid ? 0 : -VFS_EPERM;
}

int perm_root(void) { return perm_cred()->euid == 0 ? 0 : -VFS_EPERM; }

int perm_dir_modify(const struct vfs_stat *dir, const struct vfs_stat *victim) {
    int r = perm_may(dir, MAY_WRITE | MAY_EXEC);
    if (r < 0) return r;
    if (victim && (dir->mode & VFS_S_ISVTX)) {
        /* Sticky directory (/tmp): everybody may create, only owners may remove/rename. */
        const struct cred *c = perm_cred();
        if (c->euid != 0 && c->euid != victim->uid && c->euid != dir->uid) return -VFS_EPERM;
    }
    return 0;
}

int perm_chmod(const struct vfs_stat *st, uint32_t *mode) {
    int r = perm_owner(st);
    if (r < 0) return r;
    const struct cred *c = perm_cred();
    *mode &= 07777;
    if (c->euid != 0 && (*mode & VFS_S_ISGID) && !cred_in_group(c, st->gid)) *mode &= ~VFS_S_ISGID;
    return 0;
}

int perm_chown(const struct vfs_stat *st, uint32_t uid, uint32_t gid, uint32_t *kill_bits) {
    const struct cred *c = perm_cred();
    *kill_bits = 0;
    if (c->euid != 0) {
        if (c->euid != st->uid) return -VFS_EPERM;                   /* not the owner */
        if (uid != 0xFFFFFFFFu && uid != st->uid) return -VFS_EPERM; /* giving files away */
        if (gid != 0xFFFFFFFFu && gid != st->gid && !cred_in_group(c, gid)) return -VFS_EPERM;
    }
    if ((uid != 0xFFFFFFFFu || gid != 0xFFFFFFFFu) && !VFS_S_ISDIR(st->mode)) {
        *kill_bits = st->mode & VFS_S_ISUID;
        if ((st->mode & VFS_S_ISGID) && (st->mode & 0010)) *kill_bits |= VFS_S_ISGID;
    }
    return 0;
}

int perm_hardlink(const struct vfs_stat *t) {
    const struct cred *c = perm_cred();
    if (c->euid == 0 || c->euid == t->uid) return 0;
    if (!VFS_S_ISREG(t->mode)) return -VFS_EPERM;
    if (t->mode & VFS_S_ISUID) return -VFS_EPERM;
    if ((t->mode & VFS_S_ISGID) && (t->mode & 0010)) return -VFS_EPERM;
    if (perm_check(c, t, MAY_READ | MAY_WRITE) < 0) return -VFS_EPERM;
    return 0;
}

void perm_new_inode(const struct vfs_stat *dir, int is_dir, uint32_t *mode, uint32_t *uid, uint32_t *gid) {
    const struct cred *c = cred_current();   /* creation always uses the effective ids */
    *uid = c->euid;
    if (dir && (dir->mode & VFS_S_ISGID)) {
        *gid = dir->gid;                     /* BSD semantics for set-group-ID directories */
        if (is_dir) *mode |= VFS_S_ISGID;
    } else {
        *gid = c->egid;
    }
    /* A non-root user cannot create a set-group-ID file for a group it is not in. */
    if (!is_dir && (*mode & VFS_S_ISGID) && c->euid != 0 && !cred_in_group(c, *gid))
        *mode &= ~VFS_S_ISGID;
}

uint32_t perm_write_kill_bits(const struct vfs_stat *st) {
    const struct cred *c = cred_current();
    if (c->euid == 0 || !VFS_S_ISREG(st->mode)) return 0;
    uint32_t k = st->mode & VFS_S_ISUID;
    if ((st->mode & VFS_S_ISGID) && (st->mode & 0010)) k |= VFS_S_ISGID;
    return k;
}
