/* Helpers shared by the I/O system calls (kernel/fs/sys_*.c). Private to kernel/fs/.
 *
 * Every handler has the uniform signature long sys_x(long, long, long, long, long, long)
 * (see <kernel/syscall_list.h>), casts its own arguments, validates them, copies user
 * memory only through <kernel/uaccess.h>, and returns a value or a negative Linux errno. */
#ifndef KERNEL_FS_SYSCALL_IO_H
#define KERNEL_FS_SYSCALL_IO_H
#include <stddef.h>
#include <kernel/file.h>
#include <kernel/syscall.h>
#include <kernel/uaccess.h>
#include <kernel/uapi_io.h>
#include <kernel/vfs.h>

#define MAX_RW_COUNT 0x7ffff000L   /* Linux caps one read/write at this many bytes */

/* Copy a path from user space into a fresh kernel buffer (free with kfree). Returns its
 * length (0 only if allow_empty), -EFAULT, -ENAMETOOLONG or -ENOENT (empty path). */
long path_from_user(const char *upath, char **out, int allow_empty);

/* Where a relative path starts for an *at() call. Absolute paths ignore dirfd (even an
 * invalid one), as on Linux. */
int at_start(int dirfd, const char *kpath, struct vnode *out);

/* struct vfs_stat -> Linux struct stat, copied to user memory. */
int stat_to_user(const struct vfs_stat *st, void *ubuf);
/* statfs of the filesystem holding v -> Linux struct statfs in user memory. */
long statfs_to_user(struct vnode v, void *ubuf);
#endif
