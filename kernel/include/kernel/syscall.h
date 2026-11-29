/* System call dispatch. kernel/syscall/table.c is owned by the integrator. */
#ifndef KERNEL_SYSCALL_H
#define KERNEL_SYSCALL_H
#define SYSCALL(nr, name, owner) long sys_##name(long, long, long, long, long, long);
#include <kernel/syscall_list.h>
#undef SYSCALL
/* Called by the process core's `syscall` entry stub with the six raw argument registers.
 * Returns the value for RAX. Unknown numbers return -ENOSYS (and are logged once each). */
long syscall_dispatch(long nr, long a0, long a1, long a2, long a3, long a4, long a5);
const char *syscall_name(long nr); /* "?" if unknown */
#endif
