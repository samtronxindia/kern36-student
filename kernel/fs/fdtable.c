/* Per-process I/O state: descriptor table, working directory, umask, controlling terminal.
 * Implements the io_proc_* hooks of <kernel/fdtable.h>, which the process core calls at
 * process creation, fork, exec and exit.
 *
 * A descriptor table maps small integers to open file descriptions. It starts small and
 * doubles on demand up to FD_LIMIT entries. Each slot also holds the descriptor's own flag,
 * FD_CLOEXEC; everything else (offset, O_APPEND, O_NONBLOCK) lives in the shared
 * description. fork() copies the table, so parent and child hold the SAME descriptions
 * (each gets one more reference): they share offsets, exactly as POSIX requires.
 *
 * Before the scheduler runs, and for the kernel shell, the "current context" is a static
 * kernel-global one. Nothing here sleeps, and the kernel is not preempted, so the tables
 * need no lock (see the concurrency model in <kernel/proc.h>). */
#include <kernel/fdtable.h>
#include <kernel/file.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/proc.h>
#include <kernel/sched.h>
#include <kernel/string.h>
#include <kernel/tty.h>

static struct io_ctx kernel_ctx = { .umask = 022 };

struct io_ctx *io_ctx_kernel(void) { return &kernel_ctx; }

struct io_ctx *io_ctx_current(void) {
    struct proc *p = proc_current();
    if (p) {
        struct io_ctx *c = proc_io_state(p);
        if (c) return c;
    }
    return &kernel_ctx;
}

/* ---- descriptor table -------------------------------------------------------------- */

static int fdt_grow(struct fdtable *t, int need) {
    if (need >= FD_LIMIT) return -VFS_EMFILE;
    if (need < t->cap) return 0;
    int cap = t->cap ? t->cap : 16;
    while (cap <= need) cap *= 2;
    if (cap > FD_LIMIT) cap = FD_LIMIT;
    struct fd_entry *n = kzalloc(sizeof *n * (size_t)cap);
    if (!n) return -VFS_ENOMEM;
    if (t->fds) {
        memcpy(n, t->fds, sizeof *n * (size_t)t->cap);
        kfree(t->fds);
    }
    t->fds = n;
    t->cap = cap;
    return 0;
}

struct file *fd_get(int fd) {
    struct fdtable *t = &io_ctx_current()->fdt;
    if (fd < 0 || fd >= t->cap || !t->fds[fd].file) return 0;
    return file_get(t->fds[fd].file);
}

int fd_install_min(struct file *f, int minfd, int cloexec) {
    struct fdtable *t = &io_ctx_current()->fdt;
    if (minfd < 0) return -VFS_EINVAL;
    if (minfd >= FD_LIMIT) return -VFS_EMFILE;  /* Linux: EINVAL for F_DUPFD past the limit */
    int fd = minfd;
    while (fd < t->cap && t->fds[fd].file) fd++;
    int r = fdt_grow(t, fd);
    if (r < 0) return r;
    t->fds[fd].file = f;
    t->fds[fd].cloexec = (uint8_t)(cloexec != 0);
    return fd;
}

int fd_install(struct file *f, int cloexec) { return fd_install_min(f, 0, cloexec); }

int fd_close(int fd) {
    struct fdtable *t = &io_ctx_current()->fdt;
    if (fd < 0 || fd >= t->cap || !t->fds[fd].file) return -VFS_EBADF;
    struct file *f = t->fds[fd].file;
    t->fds[fd].file = 0;
    t->fds[fd].cloexec = 0;
    file_put(f);
    return 0;
}

int fd_dup2(int oldfd, int newfd, int cloexec) {
    struct fdtable *t = &io_ctx_current()->fdt;
    if (oldfd < 0 || oldfd >= t->cap || !t->fds[oldfd].file) return -VFS_EBADF;
    if (newfd < 0 || newfd >= FD_LIMIT) return -VFS_EBADF;
    int r = fdt_grow(t, newfd);
    if (r < 0) return r;
    struct file *f = file_get(t->fds[oldfd].file);
    struct file *old = t->fds[newfd].file;      /* closed silently, as dup2 specifies */
    t->fds[newfd].file = f;
    t->fds[newfd].cloexec = (uint8_t)(cloexec != 0);
    if (old) file_put(old);
    return newfd;
}

int fd_get_cloexec(int fd) {
    struct fdtable *t = &io_ctx_current()->fdt;
    if (fd < 0 || fd >= t->cap || !t->fds[fd].file) return -VFS_EBADF;
    return t->fds[fd].cloexec;
}

int fd_set_cloexec(int fd, int on) {
    struct fdtable *t = &io_ctx_current()->fdt;
    if (fd < 0 || fd >= t->cap || !t->fds[fd].file) return -VFS_EBADF;
    t->fds[fd].cloexec = (uint8_t)(on != 0);
    return 0;
}

/* ---- context lifecycle (the io_proc_* hooks) ------------------------------------------ */

static struct io_ctx *ctx_new(void) {
    struct io_ctx *c = kzalloc(sizeof *c);
    if (c) { c->umask = 022; c->users = 1; }
    return c;
}

void *io_proc_create_kthread(void) { return ctx_new(); }

void *io_proc_create_init(void) {
    struct io_ctx *c = ctx_new();
    if (!c) return 0;
    /* fds 0, 1, 2: ONE description of the console terminal, opened read-write, shared by
     * the three descriptors (as the Linux kernel's init does). Opened without going
     * through /dev, so that the devfs mount is not pinned by init forever. */
    struct file *f = file_alloc(0, 2 /* O_RDWR */);
    if (f && tty_open_console(f) == 0) {
        c->fdt.cap = 0;
        if (fdt_grow(&c->fdt, 2) == 0) {
            for (int i = 0; i < 3; i++) c->fdt.fds[i].file = i ? file_get(f) : f;
            f = 0;
        }
        c->ctty = tty_console();
    } else {
        kprintf("io: cannot open the console terminal for init\n");
    }
    if (f) file_put(f);
    return c;
}

void *io_proc_fork(void *parent_state) {
    struct io_ctx *p = parent_state, *c = ctx_new();
    if (!c) return 0;
    if (!p) return c;   /* forked from a process without I/O state: nothing to inherit */
    if (p->fdt.cap && fdt_grow(&c->fdt, p->fdt.cap - 1) < 0) { kfree(c); return 0; }
    for (int i = 0; i < p->fdt.cap; i++) {
        if (!p->fdt.fds[i].file) continue;
        c->fdt.fds[i].file = file_get(p->fdt.fds[i].file);
        c->fdt.fds[i].cloexec = p->fdt.fds[i].cloexec;
    }
    /* Holding an inode that is already held only bumps a counter; if even that fails,
     * fall back to the root directory rather than keep an unpinned cwd. */
    if (p->cwd.m && vn_hold(p->cwd) == 0) c->cwd = p->cwd;
    c->umask = p->umask;
    c->ctty = p->ctty;
    return c;
}

void io_proc_exec(void *state) {
    struct io_ctx *c = state;
    if (!c) return;
    for (int i = 0; i < c->fdt.cap; i++) {
        if (c->fdt.fds[i].file && c->fdt.fds[i].cloexec) {
            struct file *f = c->fdt.fds[i].file;
            c->fdt.fds[i].file = 0;
            c->fdt.fds[i].cloexec = 0;
            file_put(f);
        }
    }
}

/* Threads share one context: the table, cwd and umask are the process's, not a thread's.
 * Safe without a lock for the same reason as the rest of this file: nothing here sleeps,
 * and a system call that sleeps holds a reference on its struct file (fd_get), not a
 * pointer into the table, so another thread may close or dup meanwhile. */
void *io_proc_share(void *state) {
    struct io_ctx *c = state;
    if (c && c != &kernel_ctx) c->users++;
    return state;
}

void io_proc_exit(void *state) {
    struct io_ctx *c = state;
    if (!c || c == &kernel_ctx) return;
    if (--c->users > 0) return;     /* another thread of the process still uses it */
    for (int i = 0; i < c->fdt.cap; i++) {
        struct file *f = c->fdt.fds[i].file;
        if (!f) continue;
        c->fdt.fds[i].file = 0;    /* clear first: a release may look at the table */
        file_put(f);
    }
    kfree(c->fdt.fds);
    if (c->cwd.m) vn_release(c->cwd);
    kfree(c->cwd_cache);
    kfree(c);
}

int io_proc_holds(void *state, const struct file_ops *ops, const void *priv) {
    struct io_ctx *c = state;
    if (!c || c == &kernel_ctx) return 0;
    for (int i = 0; i < c->fdt.cap; i++) {
        const struct file *f = c->fdt.fds[i].file;
        if (f && f->ops == ops && f->priv == priv) return 1;
    }
    return 0;
}

/* ---- poll wake-ups --------------------------------------------------------------------- */

static struct wait_queue poll_wq;
struct wait_queue *io_poll_queue(void) { return &poll_wq; }
void io_poll_wake(void) { wq_wake_all(&poll_wq); }

int io_proc_tty(void *io_state) {
    struct io_ctx *c = io_state;
    return c && c->ctty ? tty_number(c->ctty) : 0;
}
