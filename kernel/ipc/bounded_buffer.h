/* A bounded buffer (the producer/consumer problem, OSTEP chapter 30) - the heart of a pipe.
 *
 * Writers put bytes in, readers take them out, in FIFO order, through a fixed-size ring.
 * A reader of an empty buffer sleeps until a writer adds data; a writer to a full buffer
 * sleeps until a reader makes room. One mutex protects the state; two condition variables
 * say what a sleeper is waiting for. This file and bounded_buffer.c know nothing about file
 * descriptors: kernel/ipc/pipe.c wraps them into pipe(2).
 *
 * Pipe rules implemented here (POSIX write(2), "Write requests to a pipe or FIFO"):
 *  - read returns what is there (at least 1 byte), or 0 (end of file) once the buffer is
 *    empty and no writer is left;
 *  - a write of at most BB_ATOMIC bytes goes in all at once, never interleaved with other
 *    writers; larger writes may be split;
 *  - writing with no reader left fails with EPIPE (the caller then sends SIGPIPE);
 *  - with nonblock set, nothing sleeps: EAGAIN instead;
 *  - a sleep interrupted by a signal ends the call: EINTR if nothing was transferred yet. */
#ifndef KERNEL_IPC_BOUNDED_BUFFER_H
#define KERNEL_IPC_BOUNDED_BUFFER_H
#include <stddef.h>
#include <stdint.h>
#include <kernel/sched.h>

#define BB_ATOMIC 4096          /* PIPE_BUF: writes up to this size are atomic */

struct io_buf;

struct bounded_buffer {
    char *data;                 /* the ring: size bytes */
    size_t size;
    size_t head;                /* index of the oldest byte */
    size_t count;               /* bytes stored */
    int readers, writers;       /* how many read / write ends are still open */
    struct mutex lock;          /* protects everything above */
    struct condvar not_empty;   /* readers wait here: "count > 0 or no writers" */
    struct condvar not_full;    /* writers wait here: "room, or no readers" */
    int lab6;                   /* set by bb_init: bb_read/bb_write call YOUR lab6_bb_read/
                                   lab6_bb_write (pipebuf=lab, or lab6test --pipebuf) */
};

int bb_init(struct bounded_buffer *bb, size_t size);   /* 0 or -ENOMEM; 1 reader, 1 writer */
void bb_destroy(struct bounded_buffer *bb);

/* Return bytes transferred, or a negative errno if none were. *broken is set when the write
 * found no reader (the caller sends SIGPIPE). */
int64_t bb_read(struct bounded_buffer *bb, struct io_buf *out, int nonblock);
int64_t bb_write(struct bounded_buffer *bb, struct io_buf *in, int nonblock, int *broken);

/* An end was closed: wake whoever waits for the other side. */
void bb_close_reader(struct bounded_buffer *bb);
void bb_close_writer(struct bounded_buffer *bb);

/* Snapshot for poll() and FIONREAD (no sleeping). */
size_t bb_count(const struct bounded_buffer *bb);
size_t bb_space(const struct bounded_buffer *bb);

/* ---- Lab 6 -------------------------------------------------------------------------
 * The functions students write (kernel/labs/lab6_sync.c), same contract as bb_read and
 * bb_write above. Booting with pipebuf=lab makes bb_read/bb_write call them. */
int64_t lab6_bb_read(struct bounded_buffer *bb, struct io_buf *out, int nonblock);
int64_t lab6_bb_write(struct bounded_buffer *bb, struct io_buf *in, int nonblock, int *broken);

/* Helpers for lab6_bb_read/lab6_bb_write. The caller must hold bb->lock.
 * bb_put: copy n bytes from `in` to the end of the ring (n must be <= bb_space(bb)).
 * bb_get: copy n bytes from the front of the ring to `out` (n must be <= bb->count).
 * Both return how many bytes were really moved (fewer only if *err is set to -EFAULT: a
 * bad user pointer) and update bb->count/head. A call with too large an n is cut down and
 * reported to the lab 6 tests as an overflow/underflow. */
size_t bb_put(struct bounded_buffer *bb, struct io_buf *in, size_t n, int *err);
size_t bb_get(struct bounded_buffer *bb, struct io_buf *out, size_t n, int *err);
/* How many free bytes a writer must wait for before copying more: the whole rest of an
 * atomic write (total <= BB_ATOMIC), otherwise 1 byte. */
size_t bb_room_needed(size_t total, size_t written);
#endif
