/* UNIX permission checks (milestone 4, users and privilege). Implemented in kernel/fs/perm.c,
 * which is the ONE place that decides "may this process do that to this file"; the VFS
 * (kernel/fs/vfs.c), the file system calls and exec call these functions and nothing else.
 * docs/security.md explains the rules with examples. All functions return 0 if allowed or a
 * negative errno (-EACCES for "the mode bits say no", -EPERM for "only the owner or root may
 * do that"). */
#ifndef KERNEL_PERM_H
#define KERNEL_PERM_H
#include <stdint.h>
#include <kernel/proc.h>
#include <kernel/vfs.h>

/* What the caller wants to do with the object (the rwx bits of a mode, as in Linux). */
#define MAY_EXEC  1     /* execute a file / search (pass through) a directory */
#define MAY_WRITE 2
#define MAY_READ  4

#define VFS_S_ISUID 04000u
#define VFS_S_ISGID 02000u
#define VFS_S_ISVTX 01000u

/* The credentials permission checks use right now: the current process's, or the REAL ids
 * while access()/faccessat() runs (see perm_use_real_ids). */
const struct cred *perm_cred(void);

/* THE permission check: may credentials c access an object with attributes st for `mask`
 * (MAY_READ | MAY_WRITE | MAY_EXEC)? Classic UNIX: exactly one class of bits applies -
 * owner if euid == st->uid, else group if st->gid is the egid or a supplementary group,
 * else other - and every requested bit must be set in that class. Root (euid 0) may read
 * and write anything and search any directory; it may execute a file only if at least one
 * x bit is set. Returns 0 or -EACCES. */
int perm_check(const struct cred *c, const struct vfs_stat *st, int mask);
/* perm_check with perm_cred(). */
int perm_may(const struct vfs_stat *st, int mask);

/* Owner-only operations (chmod, utimes with explicit times, ...): 0 if the caller's euid
 * owns the file or is root, else -EPERM. */
int perm_owner(const struct vfs_stat *st);

/* Removing or renaming entry `victim` from directory `dir`: the caller needs write and
 * search permission on dir; if dir has the sticky bit (/tmp, mode 1777) it must also own
 * the victim or the directory (or be root). -EACCES / -EPERM. victim may be NULL (create). */
int perm_dir_modify(const struct vfs_stat *dir, const struct vfs_stat *victim);

/* chmod: who may, and which bits survive. Returns -EPERM, or 0 and stores in *mode the
 * permission bits to set (S_ISGID is dropped when a non-root caller is not in the file's
 * group, as on Linux). */
int perm_chmod(const struct vfs_stat *st, uint32_t *mode);

/* chown: uid/gid (uint32_t)-1 = unchanged. Root may do anything; the owner may only change
 * the group, and only to a group it belongs to. -EPERM otherwise. *kill_bits is set to the
 * set-ID bits that must be cleared afterwards (Linux clears set-user-ID and set-group-ID of
 * an executable on every ownership change, even by root). */
int perm_chown(const struct vfs_stat *st, uint32_t uid, uint32_t gid, uint32_t *kill_bits);

/* link(2) to an existing file (Linux "protected_hardlinks"): the owner and root may; others
 * only to a regular, non-set-ID file they can read and write. Stops users from pinning a
 * copy of a set-user-ID program or another user's file in a directory they control. */
int perm_hardlink(const struct vfs_stat *target);

/* Owner and mode for a new inode created in directory `dir` by the current process:
 * owner = euid; group = the directory's group if it has the set-group-ID bit (and a new
 * directory inherits that bit), else egid. *mode is adjusted in place (it already has the
 * umask applied). */
void perm_new_inode(const struct vfs_stat *dir, int is_dir, uint32_t *mode, uint32_t *uid, uint32_t *gid);

/* access()/faccessat(): check with the REAL uid/gid instead of the effective ones (a
 * set-user-ID program asking "could the user who ran me do this?"). Between begin and end
 * every check (including the path walk) uses the real ids. Not nestable; nothing sleeps
 * in between (the filesystem code never sleeps). */
void perm_use_real_ids(int on);

/* Set-ID bits a write by the current process must clear (Linux file_remove_privs): writing
 * to a set-user-ID or set-group-ID executable as non-root drops those bits, so a group- or
 * world-writable set-ID program cannot be turned into a trojan. Returns the bits to clear. */
uint32_t perm_write_kill_bits(const struct vfs_stat *st);

/* Root-only operations (mount, umount, reboot, settime, ...): 0 or -EPERM. */
int perm_root(void);
#endif
