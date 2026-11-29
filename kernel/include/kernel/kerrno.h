/* Linux errno values used by the process core (kernel code returns them negated).
 * Owned by PROCESS CORE; each one is guarded so other headers may define the same names. */
#ifndef KERNEL_KERRNO_H
#define KERNEL_KERRNO_H
#ifndef EPERM
#define EPERM    1
#endif
#ifndef ENOENT
#define ENOENT   2
#endif
#ifndef ESRCH
#define ESRCH    3
#endif
#ifndef EINTR
#define EINTR    4
#endif
#ifndef EIO
#define EIO      5
#endif
#ifndef E2BIG
#define E2BIG    7
#endif
#ifndef ENOEXEC
#define ENOEXEC  8
#endif
#ifndef ECHILD
#define ECHILD   10
#endif
#ifndef EAGAIN
#define EAGAIN   11
#endif
#ifndef ENOMEM
#define ENOMEM   12
#endif
#ifndef EACCES
#define EACCES   13
#endif
#ifndef EFAULT
#define EFAULT   14
#endif
#ifndef EEXIST
#define EEXIST   17
#endif
#ifndef ENODEV
#define ENODEV   19
#endif
#ifndef EISDIR
#define EISDIR   21
#endif
#ifndef EINVAL
#define EINVAL   22
#endif
#ifndef ENAMETOOLONG
#define ENAMETOOLONG 36
#endif
#ifndef ENOSYS
#define ENOSYS   38
#endif
#ifndef ELOOP
#define ELOOP    40
#endif
#ifndef ETIMEDOUT
#define ETIMEDOUT 110
#endif
#endif
