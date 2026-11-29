/* pipe(2): two open file descriptions, a read end and a write end, around one bounded
 * buffer (bounded_buffer.c). This file is only plumbing: file operations, end-of-pipe
 * accounting, SIGPIPE, poll readiness.
 *
 * The buffer's readers/writers counters count open DESCRIPTIONS, not descriptors: dup()
 * and fork() share a description, and only its last close (file_put -> release) closes
 * that end. So "all writers closed" means every process closed every copy - which is why a
 * shell must close the unused pipe ends in each child, or a reader never sees EOF. */
#include <kernel/file.h>
#include <kernel/mm.h>
#define K36_TRACE_KERNEL
#include <kernel/io.h>
#include <kernel/pipe.h>
#include <kernel/printk.h>
#include <kernel/proc.h>
#include <kernel/trace.h>
#include "../../user/include/k36_trace.h"
#include <kernel/string.h>
#include <kernel/uaccess.h>
#include <kernel/uapi_io.h>
#include "bounded_buffer.h"

struct pipe {
    struct bounded_buffer bb;
    int ends;                   /* descriptions still open (2 -> 0) */
    uint64_t id;                /* reported as st_ino */
    struct pipe *prev, *next;   /* the live pipes, so the tracer can name their locks */
};

static uint64_t next_id = 1;
static struct pipe *all_pipes;

static void pipe_link(struct pipe *p) {
    uint64_t f = irq_save();
    p->next = all_pipes;
    if (all_pipes) all_pipes->prev = p;
    all_pipes = p;
    irq_restore(f);
}

static void pipe_unlink(struct pipe *p) {
    uint64_t f = irq_save();
    if (p->prev) p->prev->next = p->next; else all_pipes = p->next;
    if (p->next) p->next->prev = p->prev;
    irq_restore(f);
}

/* Tracing (docs/observe-iosync.md): the kernel's name for a lock or condition variable that
 * belongs to a pipe. Called by the SYNC hooks, interrupts off. */
int pipe_trace_name(const void *obj, char *out, unsigned cap) {
    for (struct pipe *p = all_pipes; p; p = p->next) {
        const char *what = obj == &p->bb.lock ? "lock" : obj == &p->bb.not_empty ? "not_empty"
                         : obj == &p->bb.not_full ? "not_full" : 0;
        if (what) {
            ksnprintf(out, cap, "pipe %lu %s", (unsigned long)p->id, what);
            return 1;
        }
    }
    return 0;
}

static void pipe_info(const struct pipe *p, struct trace_pipe_info *pi) {
    pi->id = p->id;
    pi->count = (uint32_t)p->bb.count;
    pi->size = (uint32_t)p->bb.size;
    pi->readers = (uint32_t)p->bb.readers;
    pi->writers = (uint32_t)p->bb.writers;
}

static int64_t pipe_read(struct file *f, struct io_buf *b, uint64_t *off) {
    (void)off;
    struct pipe *p = f->priv;
    int nonblock = (f->flags & K_O_NONBLOCK) != 0;
    /* Tracing: a blocking read of an empty pipe with a writer left WILL sleep (kernel code
     * is not preempted, nobody can fill the pipe between this test and the sleep). */
    struct trace_pipe_info pi;
    uint64_t blocked = 0;
    if (__builtin_expect(trace_on, 0) && !nonblock && p->bb.count == 0 && p->bb.writers > 0) {
        pipe_info(p, &pi);
        blocked = trace_pipe_block(&pi, K36TR_PIPE_READER, (long)iobuf_left(b));
    }
    int64_t r = bb_read(&p->bb, b, nonblock);
    if (__builtin_expect(blocked != 0, 0)) {
        pipe_info(p, &pi);
        trace_pipe_wake(&pi, K36TR_PIPE_READER, blocked, (long)r);
    }
    if (r > 0) io_poll_wake();          /* writers polling for POLLOUT */
    return r;
}

static int64_t pipe_write(struct file *f, struct io_buf *b, uint64_t *off) {
    (void)off;
    struct pipe *p = f->priv;
    int broken;
    int nonblock = (f->flags & K_O_NONBLOCK) != 0;
    /* Tracing: a blocking write that does not fit in the free room must sleep at least once
     * (an atomic write waits for room for all of it; a bigger one fills the pipe first). */
    struct trace_pipe_info pi;
    uint64_t blocked = 0;
    if (__builtin_expect(trace_on, 0) && !nonblock && p->bb.readers > 0 &&
        iobuf_left(b) > bb_space(&p->bb)) {
        pipe_info(p, &pi);
        blocked = trace_pipe_block(&pi, K36TR_PIPE_WRITER, (long)iobuf_left(b));
    }
    int64_t r = bb_write(&p->bb, b, nonblock, &broken);
    if (__builtin_expect(blocked != 0, 0)) {
        pipe_info(p, &pi);
        trace_pipe_wake(&pi, K36TR_PIPE_WRITER, blocked, (long)r);
    }
    if (broken) {
        if (__builtin_expect(trace_on, 0)) { pipe_info(p, &pi); trace_pipe_epipe(&pi); }
        struct proc *cur = proc_current();
        if (cur) signal_send(proc_pid(cur), K_SIGPIPE);
    }
    if (r > 0) io_poll_wake();          /* readers polling for POLLIN */
    return r;
}

static int pipe_poll_read(struct file *f) {
    struct pipe *p = f->priv;
    int ev = 0;
    if (bb_count(&p->bb)) ev |= K_POLLIN | K_POLLRDNORM;
    if (p->bb.writers == 0) ev |= K_POLLHUP;
    return ev;
}

static int pipe_poll_write(struct file *f) {
    struct pipe *p = f->priv;
    if (p->bb.readers == 0) return K_POLLERR;
    return bb_space(&p->bb) >= BB_ATOMIC ? K_POLLOUT | K_POLLWRNORM : 0;
}

static int pipe_stat(struct file *f, struct vfs_stat *st) {
    struct pipe *p = f->priv;
    memset(st, 0, sizeof *st);
    st->mode = VFS_S_IFIFO | 0600;
    st->ino = p->id;
    st->nlink = 1;
    st->blksize = BB_ATOMIC;
    st->dev = 0xfe;             /* "pipefs": no mounted filesystem */
    return 0;
}

static int pipe_ioctl(struct file *f, unsigned long cmd, unsigned long arg) {
    struct pipe *p = f->priv;
    if (cmd != K_FIONREAD) return -VFS_ENOTTY;
    int n = (int)bb_count(&p->bb);
    return copy_to_user((void *)arg, &n, sizeof n) < 0 ? -VFS_EFAULT : 0;
}

static void pipe_end_closed(struct pipe *p) {
    if (--p->ends == 0) {
        pipe_unlink(p);
        bb_destroy(&p->bb);
        kfree(p);
    }
    io_poll_wake();
}
static void pipe_release_read(struct file *f) {
    struct pipe *p = f->priv;
    bb_close_reader(&p->bb);
    pipe_end_closed(p);
}
static void pipe_release_write(struct file *f) {
    struct pipe *p = f->priv;
    if (__builtin_expect(trace_on, 0) && p->bb.writers == 1) {   /* the last write end */
        struct trace_pipe_info pi;
        pipe_info(p, &pi);
        pi.writers = 0;
        trace_pipe_eof(&pi, &p->bb.not_empty);
    }
    bb_close_writer(&p->bb);
    pipe_end_closed(p);
}

static const struct file_ops pipe_read_fops = {
    .name = "pipe-r", .read = pipe_read, .poll = pipe_poll_read, .stat = pipe_stat,
    .ioctl = pipe_ioctl, .release = pipe_release_read,
};
static const struct file_ops pipe_write_fops = {
    .name = "pipe-w", .write = pipe_write, .poll = pipe_poll_write, .stat = pipe_stat,
    .ioctl = pipe_ioctl, .release = pipe_release_write,
};

int pipe_create(int nonblock, struct file **rd, struct file **wr) {
    struct pipe *p = kzalloc(sizeof *p);
    if (!p) return -VFS_ENOMEM;
    if (bb_init(&p->bb, PIPE_BUFFER_SIZE) < 0) { kfree(p); return -VFS_ENOMEM; }
    p->id = next_id++;
    int fl = nonblock ? K_O_NONBLOCK : 0;
    struct file *r = file_alloc(&pipe_read_fops, K_O_RDONLY | fl);
    struct file *w = r ? file_alloc(&pipe_write_fops, K_O_WRONLY | fl) : 0;
    if (!r || !w) {
        if (r) { r->ops = 0; file_put(r); }
        bb_destroy(&p->bb);
        kfree(p);
        return -VFS_ENFILE;
    }
    r->priv = w->priv = p;
    p->ends = 2;
    pipe_link(p);
    *rd = r;
    *wr = w;
    return 0;
}
