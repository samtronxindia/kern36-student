/* Linux x86_64 user-space ABI for the I/O system calls: flag values, ioctl numbers and
 * structure layouts, exactly as <asm/stat.h>, <asm-generic/fcntl.h>, <asm-generic/termbits.h>,
 * <linux/dirent.h> ... define them, so statically linked Linux programs (musl) run unmodified.
 * Owned by I/O. Self-contained (stdint only) so test programs can include it too.
 * Names carry a K_ prefix (or a k_ struct prefix) so they never clash with a libc's. */
#ifndef KERNEL_UAPI_IO_H
#define KERNEL_UAPI_IO_H
#include <stdint.h>

/* ---- open(2) flags (octal, as in asm-generic/fcntl.h) ---- */
#define K_O_RDONLY    00
#define K_O_WRONLY    01
#define K_O_RDWR      02
#define K_O_ACCMODE   03
#define K_O_CREAT     0100
#define K_O_EXCL      0200
#define K_O_NOCTTY    0400
#define K_O_TRUNC     01000
#define K_O_APPEND    02000
#define K_O_NONBLOCK  04000
#define K_O_DSYNC     010000
#define K_O_ASYNC     020000
#define K_O_DIRECT    040000
#define K_O_LARGEFILE 0100000
#define K_O_DIRECTORY 0200000
#define K_O_NOFOLLOW  0400000
#define K_O_NOATIME   01000000
#define K_O_CLOEXEC   02000000
#define K_O_SYNC      04010000
#define K_O_PATH      010000000
#define K_O_TMPFILE   020200000

/* ---- *at() ---- */
#define K_AT_FDCWD            (-100)
#define K_AT_SYMLINK_NOFOLLOW 0x100
#define K_AT_REMOVEDIR        0x200
#define K_AT_EACCESS          0x200
#define K_AT_SYMLINK_FOLLOW   0x400
#define K_AT_NO_AUTOMOUNT     0x800
#define K_AT_EMPTY_PATH       0x1000

/* ---- fcntl(2) ---- */
#define K_F_DUPFD         0
#define K_F_GETFD         1
#define K_F_SETFD         2
#define K_F_GETFL         3
#define K_F_SETFL         4
#define K_F_DUPFD_CLOEXEC 1030
#define K_FD_CLOEXEC      1

/* ---- access(2) ---- */
#define K_F_OK 0
#define K_X_OK 1
#define K_W_OK 2
#define K_R_OK 4

/* ---- file types (st_mode) and getdents64 d_type ---- */
#define K_S_IFMT   0170000
#define K_S_IFSOCK 0140000
#define K_S_IFLNK  0120000
#define K_S_IFREG  0100000
#define K_S_IFBLK  0060000
#define K_S_IFDIR  0040000
#define K_S_IFCHR  0020000
#define K_S_IFIFO  0010000
#define K_DT_UNKNOWN 0
#define K_DT_FIFO    1
#define K_DT_CHR     2
#define K_DT_DIR     4
#define K_DT_BLK     6
#define K_DT_REG     8
#define K_DT_LNK     10

/* struct stat for x86_64 (arch/x86/include/uapi/asm/stat.h): 144 bytes. */
struct k_stat {
    uint64_t st_dev;
    uint64_t st_ino;
    uint64_t st_nlink;
    uint32_t st_mode;
    uint32_t st_uid;
    uint32_t st_gid;
    uint32_t __pad0;
    uint64_t st_rdev;
    int64_t st_size;
    int64_t st_blksize;
    int64_t st_blocks;          /* 512-byte units */
    uint64_t st_atime_sec, st_atime_nsec;
    uint64_t st_mtime_sec, st_mtime_nsec;
    uint64_t st_ctime_sec, st_ctime_nsec;
    int64_t __unused[3];
};
_Static_assert(sizeof(struct k_stat) == 144, "struct stat must be 144 bytes");

/* getdents64 record: d_reclen is rounded up to 8 bytes. */
struct k_dirent64 {
    uint64_t d_ino;
    int64_t d_off;              /* cookie of the next entry (for lseek/seekdir) */
    uint16_t d_reclen;
    uint8_t d_type;
    char d_name[];              /* NUL terminated */
};

/* struct statfs for x86_64 (asm-generic/statfs.h with 64-bit longs): 120 bytes. */
struct k_statfs {
    int64_t f_type, f_bsize;
    uint64_t f_blocks, f_bfree, f_bavail, f_files, f_ffree;
    int32_t f_fsid[2];
    int64_t f_namelen, f_frsize, f_flags;
    int64_t f_spare[4];
};
_Static_assert(sizeof(struct k_statfs) == 120, "struct statfs must be 120 bytes");
#define K36FS_MAGIC 0x4b333646  /* "K36F": f_type reported for K36FS */
#define K_DEVFS_MAGIC 0x1373    /* Linux DEVFS_SUPER_MAGIC */
#define K_ST_RDONLY 1

struct k_iovec { uint64_t iov_base; uint64_t iov_len; };
#define K_IOV_MAX 1024

struct k_pollfd { int32_t fd; int16_t events, revents; };
#define K_POLLIN     0x001
#define K_POLLPRI    0x002
#define K_POLLOUT    0x004
#define K_POLLERR    0x008
#define K_POLLHUP    0x010
#define K_POLLNVAL   0x020
#define K_POLLRDNORM 0x040
#define K_POLLRDBAND 0x080
#define K_POLLWRNORM 0x100
#define K_POLLWRBAND 0x200

struct k_timespec { int64_t tv_sec, tv_nsec; };
#define K_UTIME_NOW  ((1l << 30) - 1l)
#define K_UTIME_OMIT ((1l << 30) - 2l)

/* ---- terminals (asm-generic/termbits.h): the kernel's struct termios is 36 bytes. ---- */
#define K_NCCS 19
struct k_termios {
    uint32_t c_iflag, c_oflag, c_cflag, c_lflag;
    uint8_t c_line;
    uint8_t c_cc[K_NCCS];
};
_Static_assert(sizeof(struct k_termios) == 36, "kernel struct termios must be 36 bytes");
struct k_winsize { uint16_t ws_row, ws_col, ws_xpixel, ws_ypixel; };

/* c_cc indices */
#define K_VINTR 0
#define K_VQUIT 1
#define K_VERASE 2
#define K_VKILL 3
#define K_VEOF 4
#define K_VTIME 5
#define K_VMIN 6
#define K_VSWTC 7
#define K_VSTART 8
#define K_VSTOP 9
#define K_VSUSP 10
#define K_VEOL 11
#define K_VREPRINT 12
#define K_VDISCARD 13
#define K_VWERASE 14
#define K_VLNEXT 15
#define K_VEOL2 16
/* c_iflag */
#define K_IGNBRK  0000001
#define K_BRKINT  0000002
#define K_IGNPAR  0000004
#define K_PARMRK  0000010
#define K_INPCK   0000020
#define K_ISTRIP  0000040
#define K_INLCR   0000100
#define K_IGNCR   0000200
#define K_ICRNL   0000400
#define K_IUCLC   0001000
#define K_IXON    0002000
#define K_IXANY   0004000
#define K_IXOFF   0010000
#define K_IMAXBEL 0020000
#define K_IUTF8   0040000
/* c_oflag */
#define K_OPOST  0000001
#define K_OLCUC  0000002
#define K_ONLCR  0000004
#define K_OCRNL  0000010
#define K_ONOCR  0000020
#define K_ONLRET 0000040
/* c_cflag */
#define K_B38400 0000017
#define K_CS8    0000060
#define K_CREAD  0000200
#define K_HUPCL  0002000
#define K_CLOCAL 0004000
/* c_lflag */
#define K_ISIG    0000001
#define K_ICANON  0000002
#define K_ECHO    0000010
#define K_ECHOE   0000020
#define K_ECHOK   0000040
#define K_ECHONL  0000100
#define K_NOFLSH  0000200
#define K_TOSTOP  0000400
#define K_ECHOCTL 0001000
#define K_ECHOPRT 0002000
#define K_ECHOKE  0004000
#define K_FLUSHO  0010000
#define K_PENDIN  0040000
#define K_IEXTEN  0100000

/* ioctl numbers (asm-generic/ioctls.h) */
#define K_TCGETS     0x5401
#define K_TCSETS     0x5402
#define K_TCSETSW    0x5403
#define K_TCSETSF    0x5404
#define K_TCSBRK     0x5409
#define K_TCXONC     0x540A
#define K_TCFLSH     0x540B
#define K_TIOCSCTTY  0x540E
#define K_TIOCGPGRP  0x540F
#define K_TIOCSPGRP  0x5410
#define K_TIOCOUTQ   0x5411
#define K_TIOCGWINSZ 0x5413
#define K_TIOCSWINSZ 0x5414
#define K_FIONREAD   0x541B
#define K_TIOCNOTTY  0x5422
#define K_FIONBIO    0x5421
#define K_TIOCGSID   0x5429
#define K_FIONCLEX   0x5450
#define K_FIOCLEX    0x5451
/* virtual consoles (linux/vt.h) */
#define K_VT_OPENQRY    0x5600   /* first console nobody has open (int *) */
#define K_VT_GETSTATE   0x5603   /* struct k_vt_stat * */
#define K_VT_ACTIVATE   0x5606   /* switch to console arg (1-based) */
#define K_VT_WAITACTIVE 0x5607   /* wait until console arg is the active one */
/* kern36's own: where the terminal's latest input came from (int *): 1 the serial line,
 * 0 a keyboard (or nothing typed yet). resize(1) uses it: tty1 is on the screen and on the
 * serial line at once, and the two can differ in size. */
#define K_TIOCK36SERIAL 0x3601
struct k_vt_stat { uint16_t v_active, v_signal, v_state; };
#define K_TCIFLUSH  0
#define K_TCOFLUSH  1
#define K_TCIOFLUSH 2
/* block devices (linux/fs.h) */
#define K_BLKGETSIZE   0x1260
#define K_BLKSSZGET    0x1268
#define K_BLKGETSIZE64 0x80081272

/* signals used by the I/O subsystem */
#define K_SIGINT  2
#define K_SIGQUIT 3
#define K_SIGPIPE 13

/* errno values not in vfs.h */
#define K_EAGAIN 11
#define K_EFAULT 14
#define K_ENOTTY 25
#define K_EPIPE  32
#define K_ETIMEDOUT 110
#endif
