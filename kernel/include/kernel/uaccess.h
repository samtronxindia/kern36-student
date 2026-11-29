/* Access to user memory from system calls. Implemented by PROCESS CORE. FROZEN.
 * Never dereference a user pointer directly: these validate that the whole range lies in the
 * user half of the address space and is mapped with the needed permission (faulting in lazily
 * allocated pages as required), and return -EFAULT otherwise, without ever panicking. */
#ifndef KERNEL_UACCESS_H
#define KERNEL_UACCESS_H
#include <stddef.h>
int copy_from_user(void *dst, const void *user_src, size_t n);  /* 0 or -EFAULT */
int copy_to_user(void *user_dst, const void *src, size_t n);    /* 0 or -EFAULT */
/* Copies a NUL-terminated string; returns its length (without NUL), -EFAULT, or
 * -ENAMETOOLONG if no NUL within cap bytes. */
long strncpy_from_user(char *dst, const char *user_src, size_t cap);
int clear_user(void *user_dst, size_t n);
#endif
