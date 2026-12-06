/* kern36 compatibility for FreeBSD sed (third_party/freebsd-sed), force-included into every
 * sed source file by build.mk (gcc -include). It supplies the BSD types and macros the
 * imported files expect from FreeBSD's headers and kern36's C library does not have.
 * The wide-character functions are in compat/wchar.h, compat/wctype.h and compat.c. */
#ifndef K36_SED_COMPAT_H
#define K36_SED_COMPAT_H
#include <sys/types.h>
#include <sys/stat.h>

/* <sys/types.h> on BSD */
typedef unsigned char u_char;
typedef unsigned short u_short;
typedef unsigned int u_int;
typedef unsigned long u_long;

/* <sys/stat.h> on BSD */
#ifndef ACCESSPERMS
#define ACCESSPERMS (S_IRWXU | S_IRWXG | S_IRWXO)                     /* 0777 */
#endif
#ifndef ALLPERMS
#define ALLPERMS (S_ISUID | S_ISGID | S_ISVTX | S_IRWXU | S_IRWXG | S_IRWXO) /* 07777 */
#endif
#ifndef DEFFILEMODE
#define DEFFILEMODE (S_IRUSR | S_IWUSR | S_IRGRP | S_IWGRP | S_IROTH | S_IWOTH) /* 0666 */
#endif

/* <sys/cdefs.h> on BSD */
#ifndef __dead2
#define __dead2 __attribute__((__noreturn__))
#endif
#ifndef __unused
#define __unused __attribute__((__unused__))
#endif
#ifndef __unreachable
#define __unreachable() __builtin_unreachable()
#endif
#ifndef __FBSDID
#define __FBSDID(s) struct __hack
#endif

/* <limits.h>: POSIX minimum for utilities' line buffers (sed uses it for label and file
 * name buffers; pattern and hold space lines are unlimited). */
#ifndef _POSIX2_LINE_MAX
#define _POSIX2_LINE_MAX 2048
#endif

/* <err.h> and <stdlib.h> on BSD; implemented in compat.c. */
void errc(int status, int code, const char *fmt, ...)
    __attribute__((__noreturn__, format(printf, 3, 4)));
const char *getprogname(void);
#endif
