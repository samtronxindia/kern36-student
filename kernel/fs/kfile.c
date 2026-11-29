/* kfile: kernel-internal read access to files, for the ELF loader and "#!" scripts.
 * A kfile is an open file description that is in no descriptor table, so loading a program
 * never uses (or leaks) a slot of the process's table. Paths resolve relative to the
 * current context's cwd (the calling process's, or "/" before the scheduler runs). */
#include <kernel/fdtable.h>
#include <kernel/file.h>
#include <kernel/mm.h>
#include <kernel/vfs.h>

struct kfile { struct file *f; };

static int kopen(const char *path, int flags, struct kfile **out) {
    struct vnode cwd = { 0, 0 };
    struct file *f;
    int r = vfs_open_file(cwd, path, flags, 0, &f);
    if (r < 0) return r;
    if (f->ops != &vfs_reg_fops) {   /* only regular files can be executed or read here */
        int dir = f->ops == &vfs_dir_fops;
        file_put(f);
        return dir ? -VFS_EISDIR : -VFS_EACCES;
    }
    struct kfile *k = kmalloc(sizeof *k);
    if (!k) { file_put(f); return -VFS_ENOMEM; }
    k->f = f;
    *out = k;
    return 0;
}

int kfile_open(const char *path, struct kfile **out) { return kopen(path, VFS_O_RDONLY, out); }
int kfile_open_exec(const char *path, struct kfile **out) {
    return kopen(path, VFS_O_RDONLY | VFS_O_KEXEC, out);
}

int64_t kfile_pread(struct kfile *k, void *buf, size_t len, uint64_t off) {
    struct io_buf b = { buf, len, 0, 0 };
    return file_read_at(k->f, &b, &off);
}

int kfile_stat(struct kfile *k, struct vfs_stat *st) { return file_stat(k->f, st); }

void kfile_close(struct kfile *k) {
    if (!k) return;
    file_put(k->f);
    kfree(k);
}
