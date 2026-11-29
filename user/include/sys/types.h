#ifndef _SYS_TYPES_H
#define _SYS_TYPES_H
#include <stddef.h>
#include <stdint.h>
typedef long ssize_t;
typedef long off_t;
typedef long off64_t;
typedef int pid_t;
typedef unsigned int uid_t;
typedef unsigned int gid_t;
typedef unsigned int mode_t;
typedef unsigned long dev_t;
typedef unsigned long ino_t;
typedef unsigned long nlink_t;
typedef long blksize_t;
typedef long blkcnt_t;
typedef long time_t;
typedef long suseconds_t;
typedef unsigned int useconds_t;
typedef int clockid_t;
typedef long clock_t;
typedef unsigned long fsblkcnt_t;
typedef unsigned long fsfilcnt_t;
typedef unsigned int id_t;
typedef int key_t;
#define major(d) ((unsigned)(((d) >> 8) & 0xfff) | (unsigned)(((d) >> 32) & ~0xfffu))
#define minor(d) ((unsigned)((d) & 0xff) | (unsigned)(((d) >> 12) & ~0xffu))
#define makedev(ma, mi) ((((dev_t)(ma) & 0xfff) << 8) | ((dev_t)(mi) & 0xff) | (((dev_t)(mi) & ~0xffull) << 12) | (((dev_t)(ma) & ~0xfffull) << 32))
#endif
