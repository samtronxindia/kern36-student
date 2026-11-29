/* Device files. Implemented by I/O (kernel/dev/). Device numbers are DEV_MKDEV(major, minor)
 * from <kernel/file.h>; see kernel/dev/devices.c for the list. */
#ifndef KERNEL_DEV_H
#define KERNEL_DEV_H
#include <stddef.h>
#include <stdint.h>

#define DEV_BLOCK_MAJOR 8   /* block device N of the block layer is 8:N */

/* perm: permission bits of the /dev node; gid: its group (owner is always root). */
struct chrdev_info { const char *name; uint32_t rdev; uint32_t perm; uint32_t gid; };
#define DEV_GID_TTY 5       /* group "tty" in /etc/group: may write to the console */
extern const struct chrdev_info dev_chr_table[];  /* NULL-name terminated */

/* Non-cryptographic random bytes (the /dev/urandom generator). */
void dev_random_bytes(void *out, size_t n);
#endif
