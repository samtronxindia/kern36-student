/* Hooks between the process core and the I/O subsystem. Implemented by I/O (kernel/fs/,
 * kernel/tty/), called by PROCESS CORE. FROZEN. */
#ifndef KERNEL_FDTABLE_H
#define KERNEL_FDTABLE_H
#include <stddef.h>
#include <stdint.h>
#include <kernel/vfs.h>

/* Lifecycle of the per-process I/O state returned by proc_io_state(). */
void *io_proc_create_init(void);        /* for PID 1: fds 0,1,2 open on the console tty, cwd "/", umask 022 */
void *io_proc_create_kthread(void);     /* for kernel threads: no descriptors, cwd "/" */
void *io_proc_fork(void *parent_state); /* new table sharing the open file descriptions; copies cwd, umask; NULL on ENOMEM */
void io_proc_exec(void *state);         /* close descriptors marked FD_CLOEXEC */
void io_proc_exit(void *state);         /* drop a reference; the last one closes everything and frees the state */
/* Addition (threads): one more user of the same state (clone with CLONE_FILES|CLONE_FS
 * shares the descriptor table, cwd and umask). Returns state. */
void *io_proc_share(void *state);

/* Does the process whose io state this is hold a descriptor for an open file with these ops and
 * priv (netstat -p asks it for sockets)? A NULL state holds nothing. */
struct file_ops;
int io_proc_holds(void *state, const struct file_ops *ops, const void *priv);

/* Kernel-internal file access for the ELF loader and "#!" scripts. Paths are resolved
 * relative to the current process's cwd (or "/" before the scheduler runs). */
struct kfile;
int kfile_open(const char *path, struct kfile **out);                     /* 0 or -errno; follows symlinks */
/* Milestone 4: open for execve - the directories on the path need search permission, but
 * the file itself is NOT checked for read permission (the caller checks MAY_EXEC). */
int kfile_open_exec(const char *path, struct kfile **out);
int64_t kfile_pread(struct kfile *f, void *buf, size_t len, uint64_t off); /* bytes read or -errno */
int kfile_stat(struct kfile *f, struct vfs_stat *st);
void kfile_close(struct kfile *f);
#endif
