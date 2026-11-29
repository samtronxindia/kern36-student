/* Pipes. Implemented by I/O (kernel/ipc/pipe.c on top of kernel/ipc/bounded_buffer.c). */
#ifndef KERNEL_PIPE_H
#define KERNEL_PIPE_H
struct file;
#define PIPE_BUFFER_SIZE (16 * 1024)  /* bytes buffered per pipe (Linux: 64 KiB) */
/* Create a pipe: two new descriptions (read end, write end), not yet in any table. */
int pipe_create(int nonblock, struct file **rd, struct file **wr);
#endif
