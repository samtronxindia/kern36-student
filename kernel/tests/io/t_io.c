/* t_io: the I/O subsystem test suite, run as PID 1 (kernel command line init=/bin/t_io).
 *
 * Prints one "PASS name" / "FAIL name (...)" line per check on the console terminal (which
 * reaches the serial port), and finally "IOTEST DONE pass=N fail=M". The interactive
 * terminal tests print "@@ READY <step>" markers and wait for kernel/tests/io/run_io_tests.py
 * to type over the serial port or through the PS/2 keyboard (QEMU monitor sendkey).
 *
 * Sections: files, errors, directories, links, dup/fcntl, fork sharing, pipes, pipelines
 * with exec, /dev, poll, terminal ioctls, interactive terminal, musl programs, leak check,
 * fuzzing, umount/mount, persistence. */
#include "sys.h"

static char big[1 << 20];          /* 1 MiB scratch */
static char rbuf[1 << 20];
static char kinfo_buf[8192];

static long kinfo_val(const char *key) {
    long n = sys_kinfo(K36_KINFO_IOSTAT, kinfo_buf, sizeof kinfo_buf);
    if (n < 0) return -1;
    const char *p = sstr(kinfo_buf, key);
    if (!p) return -1;
    p += slen(key);
    while (*p == ' ') p++;
    long v = 0;
    while (*p >= '0' && *p <= '9') v = v * 10 + (*p++ - '0');
    return v;
}

static int write_all(int fd, const void *b, size_t n) {
    const char *p = b;
    while (n) {
        long r = sys_write(fd, p, n);
        if (r <= 0) return -1;
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

static long read_full(int fd, void *b, size_t n) {
    char *p = b;
    size_t got = 0;
    while (got < n) {
        long r = sys_read(fd, p + got, n - got);
        if (r < 0) return r;
        if (r == 0) break;
        got += (size_t)r;
    }
    return (long)got;
}

static int wait_child(int pid) {
    int st = 0;
    long r;
    do r = sys_wait4(pid, &st, 0); while (r == -EINTR);
    return r == pid ? st : -1;
}

/* ===================================================================================== */
static void test_files(void) {
    out("== files\n");
    sc1(SYS_mkdir, 0); /* harmless EFAULT probe */
    sc2(SYS_mkdir, "/iot", 0755);
    long fd = sys_open("/iot/f1", K_O_CREAT | K_O_RDWR | K_O_TRUNC, 0644);
    CHECK(fd >= 3, "open O_CREAT returns lowest free fd");
    CHECK_EQ(sys_write(fd, "hello world", 11), 11, "write 11 bytes");
    CHECK_EQ(sys_lseek(fd, 0, 1), 11, "lseek SEEK_CUR after write");
    CHECK_EQ(sys_lseek(fd, 0, 0), 0, "lseek SEEK_SET 0");
    char b[64];
    memset(b, 0, sizeof b);
    CHECK_EQ(sys_read(fd, b, 5), 5, "read 5");
    CHECK(!mcmp(b, "hello", 5), "read data matches");
    CHECK_EQ(sc4(SYS_pread64, fd, b, 5, 6), 5, "pread64 at 6");
    CHECK(!mcmp(b, "world", 5), "pread64 data");
    CHECK_EQ(sys_lseek(fd, 0, 1), 5, "pread does not move offset");
    CHECK_EQ(sc4(SYS_pwrite64, fd, "W", 1, 6), 1, "pwrite64");
    CHECK_EQ(sys_lseek(fd, 0, 2), 11, "lseek SEEK_END");
    CHECK_EQ(sys_lseek(fd, -3, 2), 8, "lseek SEEK_END -3");
    CHECK_EQ(sys_lseek(fd, -100, 1), -EINVAL, "lseek before start: EINVAL");
    CHECK_EQ(sys_lseek(fd, 0, 9), -EINVAL, "lseek bad whence: EINVAL");
    /* readv / writev */
    struct k_iovec iov[3] = { { (uint64_t)"ab", 2 }, { (uint64_t)"", 0 }, { (uint64_t)"cde", 3 } };
    sys_lseek(fd, 0, 0);
    CHECK_EQ(sc3(SYS_writev, fd, iov, 3), 5, "writev 3 iovecs");
    char x1[2], x2[10];
    struct k_iovec riov[2] = { { (uint64_t)x1, 2 }, { (uint64_t)x2, 10 } };
    sys_lseek(fd, 0, 0);
    CHECK_EQ(sc3(SYS_readv, fd, riov, 2), 11, "readv short at EOF");
    CHECK(!mcmp(x1, "ab", 2) && !mcmp(x2, "cde Worl", 8), "readv data");
    CHECK_EQ(sc3(SYS_readv, fd, riov, -1), -EINVAL, "readv negative count");
    CHECK_EQ(sc3(SYS_readv, fd, riov, 5000), -EINVAL, "readv count > IOV_MAX");
    CHECK_EQ(sc3(SYS_readv, fd, (void *)8, 1), -EFAULT, "readv bad iov pointer");
    /* fstat */
    struct k_stat st;
    CHECK_EQ(sc2(SYS_fstat, fd, &st), 0, "fstat");
    CHECK(st.st_size == 11 && (st.st_mode & K_S_IFMT) == K_S_IFREG && (st.st_mode & 0777) == 0644 - 0,
          "fstat size/type/mode (umask 022)");
    CHECK(st.st_nlink == 1 && st.st_blksize == 4096, "fstat nlink/blksize");
    /* ftruncate / truncate */
    CHECK_EQ(sc2(SYS_ftruncate, fd, 3), 0, "ftruncate 3");
    sc2(SYS_fstat, fd, &st);
    CHECK_EQ(st.st_size, 3, "size after ftruncate");
    CHECK_EQ(sc2(SYS_truncate, "/iot/f1", 100000), 0, "truncate extends");
    sc2(SYS_fstat, fd, &st);
    CHECK_EQ(st.st_size, 100000, "size after truncate");
    sys_lseek(fd, 50000, 0);
    CHECK_EQ(sys_read(fd, b, 8), 8, "read hole");
    CHECK(b[0] == 0 && b[7] == 0, "hole reads zeros");
    CHECK_EQ(sc2(SYS_ftruncate, fd, -1), -EINVAL, "ftruncate negative");
    CHECK_EQ(sc1(SYS_fsync, fd), 0, "fsync");
    CHECK_EQ(sc1(SYS_fdatasync, fd), 0, "fdatasync");
    CHECK_EQ(sys_close(fd), 0, "close");
    CHECK_EQ(sys_close(fd), -EBADF, "close twice: EBADF");
    /* O_EXCL, O_TRUNC, O_APPEND, creat */
    CHECK_EQ(sys_open("/iot/f1", K_O_CREAT | K_O_EXCL | K_O_WRONLY, 0644), -EEXIST, "O_EXCL on existing");
    fd = sys_open("/iot/f1", K_O_WRONLY | K_O_APPEND, 0);
    sys_lseek(fd, 0, 0);
    CHECK_EQ(sys_write(fd, "Z", 1), 1, "append write");
    CHECK_EQ(sys_lseek(fd, 0, 1), 100001, "O_APPEND writes at end");
    CHECK_EQ(sys_read(fd, b, 1), -EBADF, "read on O_WRONLY: EBADF");
    sys_close(fd);
    fd = sys_open("/iot/f1", K_O_RDONLY | K_O_TRUNC, 0);   /* Linux truncates even O_RDONLY */
    CHECK(fd >= 0, "open O_RDONLY|O_TRUNC");
    CHECK_EQ(sys_write(fd, "x", 1), -EBADF, "write on O_RDONLY: EBADF");
    sc2(SYS_fstat, fd, &st);
    CHECK_EQ(st.st_size, 0, "O_TRUNC truncated");
    sys_close(fd);
    fd = sc2(SYS_creat, "/iot/f2", 0600);
    CHECK(fd >= 0, "creat");
    CHECK_EQ(sys_read(fd, b, 1), -EBADF, "creat is write-only");
    sys_close(fd);
    /* umask */
    long old = sc1(SYS_umask, 077);
    CHECK_EQ(old, 022, "umask returns old value 022");
    fd = sys_open("/iot/f3", K_O_CREAT | K_O_WRONLY, 0666);
    sc2(SYS_fstat, fd, &st);
    CHECK_EQ(st.st_mode & 0777, 0600, "umask 077 applied");
    sys_close(fd);
    sc1(SYS_umask, 022);
    /* chmod / fchmod / fchmodat */
    CHECK_EQ(sc2(SYS_chmod, "/iot/f3", 0751), 0, "chmod");
    sc2(SYS_stat, "/iot/f3", &st);
    CHECK_EQ(st.st_mode & 07777, 0751, "chmod stored");
    fd = sys_open("/iot/f3", K_O_RDONLY, 0);
    CHECK_EQ(sc2(SYS_fchmod, fd, 0640), 0, "fchmod");
    sys_close(fd);
    CHECK_EQ(sc4(SYS_fchmodat, K_AT_FDCWD, "/iot/f3", 0444, 0), 0, "fchmodat");
    sc2(SYS_stat, "/iot/f3", &st);
    CHECK_EQ(st.st_mode & 07777, 0444, "fchmodat stored");
    CHECK_EQ(sc3(SYS_chown, "/iot/f3", 0, 0), 0, "chown accepted");
    CHECK_EQ(sc3(SYS_chown, "/iot/nope", 0, 0), -ENOENT, "chown missing: ENOENT");
    CHECK_EQ(sc3(SYS_lchown, "/iot/f3", 0, 0), 0, "lchown");
    /* access */
    CHECK_EQ(sc2(SYS_access, "/iot/f3", K_R_OK | K_W_OK), 0, "access R_OK|W_OK as root");
    CHECK_EQ(sc2(SYS_access, "/iot/f3", K_X_OK), -EACCES, "access X_OK without x bits");
    CHECK_EQ(sc2(SYS_access, "/iot", K_X_OK), 0, "access X_OK directory");
    CHECK_EQ(sc2(SYS_access, "/iot/nope", K_F_OK), -ENOENT, "access missing");
    CHECK_EQ(sc2(SYS_access, "/iot/f3", 8), -EINVAL, "access bad mode");
    CHECK_EQ(sc4(SYS_faccessat, K_AT_FDCWD, "f3", 0, 0), -ENOENT, "faccessat relative to cwd /");
    /* utimensat */
    CHECK_EQ(sc4(SYS_utimensat, K_AT_FDCWD, "/iot/f3", 0, 0), 0, "utimensat accepted");
    struct k_timespec bad[2] = { { 0, 2000000000 }, { 0, 0 } };
    CHECK_EQ(sc4(SYS_utimensat, K_AT_FDCWD, "/iot/f3", bad, 0), -EINVAL, "utimensat bad nsec");
    /* statfs */
    struct k_statfs sf;
    CHECK_EQ(sc2(SYS_statfs, "/", &sf), 0, "statfs /");
    CHECK(sf.f_type == K36FS_MAGIC && sf.f_bsize == 4096 && sf.f_blocks > 0 && sf.f_namelen == 255,
          "statfs fields");
    fd = sys_open("/dev/null", K_O_RDONLY, 0);
    CHECK_EQ(sc2(SYS_fstatfs, fd, &sf), 0, "fstatfs /dev/null");
    CHECK_EQ(sf.f_type, K_DEVFS_MAGIC, "fstatfs devfs magic");
    sys_close(fd);
    CHECK_EQ(sc0(SYS_sync), 0, "sync");
    /* big write + read back through the 64 KiB chunking */
    for (size_t i = 0; i < sizeof big; i++) big[i] = (char)(i * 7 + (i >> 9));
    fd = sys_open("/iot/big", K_O_CREAT | K_O_RDWR | K_O_TRUNC, 0644);
    CHECK_EQ(sys_write(fd, big, sizeof big), (long)sizeof big, "write 1 MiB in one call");
    sys_lseek(fd, 0, 0);
    CHECK_EQ(sys_read(fd, rbuf, sizeof rbuf), (long)sizeof rbuf, "read 1 MiB in one call");
    CHECK(!mcmp(rbuf, big, sizeof big), "1 MiB data matches");
    sys_close(fd);
    sc1(SYS_unlink, "/iot/big");
}

static void test_errors(void) {
    out("== errors\n");
    char b[16];
    CHECK_EQ(sys_read(999, b, 1), -EBADF, "read bad fd");
    CHECK_EQ(sys_read(-1, b, 1), -EBADF, "read fd -1");
    CHECK_EQ(sys_write(5000, b, 1), -EBADF, "write fd beyond limit");
    CHECK_EQ(sys_open(0, K_O_RDONLY, 0), -EFAULT, "open NULL path");
    CHECK_EQ(sys_open((char *)0xffff800000001000ul, K_O_RDONLY, 0), -EFAULT, "open kernel pointer");
    CHECK_EQ(sys_open("", K_O_RDONLY, 0), -ENOENT, "open empty path");
    CHECK_EQ(sys_open("/nonexistent/x", K_O_RDONLY, 0), -ENOENT, "open missing dir");
    CHECK_EQ(sys_open("/iot/f2/x", K_O_RDONLY, 0), -ENOTDIR, "open through a file: ENOTDIR");
    CHECK_EQ(sys_open("/iot/f2", K_O_RDONLY | K_O_DIRECTORY, 0), -ENOTDIR, "O_DIRECTORY on file");
    CHECK_EQ(sys_open("/iot", K_O_WRONLY, 0), -EISDIR, "open dir for writing: EISDIR");
    CHECK_EQ(sys_open("/iot", 3, 0), -EINVAL, "open access mode 3: EINVAL");
    static char longp[1100];
    memset(longp, 'a', sizeof longp - 1);
    longp[0] = '/';
    CHECK_EQ(sys_open(longp, K_O_RDONLY, 0), -ENAMETOOLONG, "path >= PATH_MAX");
    static char longn[300];
    memset(longn, 'b', sizeof longn - 1);
    longn[0] = '/';
    CHECK_EQ(sys_open(longn, K_O_RDONLY, 0), -ENAMETOOLONG, "component > NAME_MAX");
    long fd = sys_open("/iot/f2", K_O_RDWR, 0);
    CHECK_EQ(sys_read(fd, (void *)1, 10), 0, "read at EOF with bad buffer returns 0");
    sys_write(fd, "data", 4);
    sys_lseek(fd, 0, 0);
    CHECK_EQ(sys_read(fd, (void *)1, 10), -EFAULT, "read into bad buffer: EFAULT");
    CHECK_EQ(sys_read(fd, (void *)0xffff800000000000ul, 4), -EFAULT, "read into kernel memory: EFAULT");
    CHECK_EQ(sys_write(fd, (void *)0x10, 4), -EFAULT, "write from bad buffer: EFAULT");
    CHECK_EQ(sys_write(fd, b, 0), 0, "write 0 bytes");
    sys_close(fd);
    fd = sys_open("/iot", K_O_RDONLY, 0);
    CHECK_EQ(sys_read(fd, b, 4), -EISDIR, "read a directory: EISDIR");
    sys_close(fd);
    int p[2];
    sys_pipe(p);
    CHECK_EQ(sys_lseek(p[0], 0, 0), -ESPIPE, "lseek on pipe: ESPIPE");
    CHECK_EQ(sc4(SYS_pread64, p[0], b, 1, 0), -ESPIPE, "pread on pipe: ESPIPE");
    CHECK_EQ(sys_write(p[0], "x", 1), -EBADF, "write to read end: EBADF");
    CHECK_EQ(sys_ioctl(p[0], K_TCGETS, b), -ENOTTY, "TCGETS on pipe: ENOTTY");
    sys_close(p[0]);
    sys_close(p[1]);
    fd = sys_open("/iot/f2", K_O_RDONLY, 0);
    struct k_termios t;
    CHECK_EQ(sys_ioctl(fd, K_TCGETS, &t), -ENOTTY, "TCGETS on file: ENOTTY (isatty false)");
    CHECK_EQ(sc4(SYS_pread64, fd, b, 1, -1), -EINVAL, "pread negative offset");
    sys_close(fd);
    /* EMFILE: fill the table */
    int n = 0, last = -1;
    for (;;) {
        long r = sys_open("/dev/null", K_O_RDONLY, 0);
        if (r < 0) { CHECK_EQ(r, -EMFILE, "open past 1024 descriptors: EMFILE"); break; }
        last = (int)r;
        n++;
        if (n > 2000) break;
    }
    CHECK(n >= 1000 && last == 1023, "1024 descriptors available");
    CHECK_EQ(sc2(SYS_dup2, 0, 1024), -EBADF, "dup2 beyond limit: EBADF");
    for (int i = 3; i <= last; i++) sys_close(i);
    CHECK_EQ(sys_open("/dev/null", K_O_RDONLY, 0), 3, "descriptors reusable after closing");
    sys_close(3);
    CHECK_EQ(sc3(SYS_getdents64, 0, b, sizeof b), -ENOTDIR, "getdents64 on tty: ENOTDIR");
    CHECK_EQ(sc2(SYS_fcntl, 0, 999), -EINVAL, "fcntl bad cmd");
    CHECK_EQ(sc2(SYS_fcntl, 77, K_F_GETFD), -EBADF, "fcntl bad fd");
    CHECK_EQ(sc2(SYS_getcwd, b, 1), -ERANGE, "getcwd tiny buffer: ERANGE");
    CHECK_EQ(sc2(SYS_getcwd, 0, 100), -EFAULT, "getcwd NULL: EFAULT");
    CHECK_EQ(sc3(SYS_poll, 0, 5000, 0), -EINVAL, "poll nfds too big");
    CHECK_EQ(sc3(SYS_k36_kinfo, 99, b, 16), -EINVAL, "k36_kinfo unknown");
}

/* ===================================================================================== */
static void test_dirs(void) {
    out("== directories\n");
    CHECK_EQ(sc2(SYS_mkdir, "/iot/d", 0755), 0, "mkdir");
    CHECK_EQ(sc2(SYS_mkdir, "/iot/d", 0755), -EEXIST, "mkdir existing: EEXIST");
    CHECK_EQ(sc2(SYS_mkdir, "/iot/nope/x", 0755), -ENOENT, "mkdir missing parent");
    CHECK_EQ(sc1(SYS_chdir, "/iot/d"), 0, "chdir");
    char cwd[256];
    CHECK_EQ(sc2(SYS_getcwd, cwd, sizeof cwd), 7, "getcwd length incl. NUL");
    CHECK(!scmp(cwd, "/iot/d"), "getcwd /iot/d");
    long fd = sys_open("rel", K_O_CREAT | K_O_WRONLY, 0644);
    CHECK(fd >= 0, "create relative to cwd");
    sys_close(fd);
    CHECK_EQ(sc2(SYS_access, "/iot/d/rel", 0), 0, "relative create landed in cwd");
    CHECK_EQ(sc1(SYS_chdir, ".."), 0, "chdir ..");
    sc2(SYS_getcwd, cwd, sizeof cwd);
    CHECK(!scmp(cwd, "/iot"), "getcwd after ..");
    long dfd = sys_open("/iot/d", K_O_RDONLY | K_O_DIRECTORY, 0);
    CHECK(dfd >= 0, "open directory O_DIRECTORY");
    CHECK_EQ(sc1(SYS_fchdir, dfd), 0, "fchdir");
    sc2(SYS_getcwd, cwd, sizeof cwd);
    CHECK(!scmp(cwd, "/iot/d"), "getcwd after fchdir");
    sc1(SYS_chdir, "/");
    /* *at() with a dirfd */
    fd = sc4(SYS_openat, dfd, "at1", K_O_CREAT | K_O_WRONLY, 0644);
    CHECK(fd >= 0, "openat dirfd");
    sys_close(fd);
    CHECK_EQ(sc2(SYS_access, "/iot/d/at1", 0), 0, "openat created in dirfd");
    CHECK_EQ(sc3(SYS_mkdirat, dfd, "sub", 0755), 0, "mkdirat");
    struct k_stat st;
    CHECK_EQ(sc4(SYS_newfstatat, dfd, "sub", &st, 0), 0, "newfstatat dirfd");
    CHECK_EQ(st.st_mode & K_S_IFMT, K_S_IFDIR, "newfstatat type dir");
    CHECK_EQ(sc4(SYS_newfstatat, dfd, "", &st, K_AT_EMPTY_PATH), 0, "newfstatat AT_EMPTY_PATH");
    CHECK_EQ(sc4(SYS_newfstatat, dfd, "", &st, 0), -ENOENT, "newfstatat empty path without flag");
    CHECK_EQ(sc4(SYS_newfstatat, dfd, "sub", &st, 0x8000), -EINVAL, "newfstatat bad flags");
    CHECK_EQ(sc4(SYS_newfstatat, 0, "x", &st, 0), -ENOTDIR, "newfstatat dirfd not a directory");
    CHECK_EQ(sc4(SYS_newfstatat, 555, "/iot", &st, 0), 0, "absolute path ignores bad dirfd");
    CHECK_EQ(sc4(SYS_newfstatat, 555, "x", &st, 0), -EBADF, "relative path with bad dirfd: EBADF");
    CHECK_EQ(sc4(SYS_renameat, dfd, "at1", dfd, "at2"), 0, "renameat");
    CHECK_EQ(sc5(SYS_linkat, dfd, "at2", dfd, "at3", 0), 0, "linkat");
    CHECK_EQ(sc4(SYS_newfstatat, dfd, "at3", &st, 0), 0, "stat hard link");
    CHECK_EQ(st.st_nlink, 2, "nlink 2 after linkat");
    CHECK_EQ(sc3(SYS_symlinkat, "at2", dfd, "sl"), 0, "symlinkat");
    char lb[64];
    CHECK_EQ(sc4(SYS_readlinkat, dfd, "sl", lb, sizeof lb), 3, "readlinkat");
    CHECK(!mcmp(lb, "at2", 3), "readlinkat target");
    CHECK_EQ(sc4(SYS_readlinkat, dfd, "sl", lb, 2), 2, "readlinkat truncates");
    CHECK_EQ(sc4(SYS_readlinkat, dfd, "at2", lb, 64), -EINVAL, "readlink on file: EINVAL");
    CHECK_EQ(sc4(SYS_readlinkat, dfd, "sl", lb, 0), -EINVAL, "readlink size 0: EINVAL");
    CHECK_EQ(sc4(SYS_newfstatat, dfd, "sl", &st, K_AT_SYMLINK_NOFOLLOW), 0, "lstat-like newfstatat");
    CHECK_EQ(st.st_mode & K_S_IFMT, K_S_IFLNK, "AT_SYMLINK_NOFOLLOW sees the link");
    CHECK_EQ(sc2(SYS_lstat, "/iot/d/sl", &st), 0, "lstat");
    CHECK_EQ(st.st_mode & K_S_IFMT, K_S_IFLNK, "lstat type link");
    CHECK_EQ(sc2(SYS_stat, "/iot/d/sl", &st), 0, "stat follows link");
    CHECK_EQ(st.st_mode & K_S_IFMT, K_S_IFREG, "stat type reg");
    CHECK_EQ(sys_open("/iot/d/sl", K_O_RDONLY | K_O_NOFOLLOW, 0), -ELOOP, "O_NOFOLLOW on link: ELOOP");
    fd = sys_open("/iot/d/sl", K_O_PATH | K_O_NOFOLLOW, 0);
    CHECK(fd >= 0, "O_PATH|O_NOFOLLOW opens the link");
    CHECK_EQ(sys_read(fd, lb, 1), -EBADF, "read O_PATH: EBADF");
    sys_close(fd);
    CHECK_EQ(sc3(SYS_unlinkat, dfd, "sub", 0), -EISDIR, "unlinkat dir without AT_REMOVEDIR");
    CHECK_EQ(sc3(SYS_unlinkat, dfd, "sub", K_AT_REMOVEDIR), 0, "unlinkat AT_REMOVEDIR");
    CHECK_EQ(sc3(SYS_unlinkat, dfd, "x", 0x1), -EINVAL, "unlinkat bad flag");
    CHECK_EQ(sc1(SYS_rmdir, "/iot/d"), -ENOTEMPTY, "rmdir non-empty: ENOTEMPTY");
    CHECK_EQ(sc1(SYS_rmdir, "/iot/d/at2"), -ENOTDIR, "rmdir file: ENOTDIR");
    CHECK_EQ(sc1(SYS_unlink, "/iot/d"), -EISDIR, "unlink dir: EISDIR");
    CHECK_EQ(sc2(SYS_rename, "/iot/d", "/iot/d/x"), -EINVAL, "rename into own subtree");
    CHECK_EQ(sc2(SYS_link, "/iot/d", "/iot/dl"), -EPERM, "link a directory: EPERM");
    CHECK_EQ(sc2(SYS_symlink, "x", "/iot/d/sl"), -EEXIST, "symlink existing");
    CHECK_EQ(sc2(SYS_rename, "/dev", "/devx"), -EBUSY, "rename mount point: EBUSY");
    CHECK_EQ(sc1(SYS_rmdir, "/dev"), -EBUSY, "rmdir mount point: EBUSY");
    CHECK_EQ(sc2(SYS_rename, "/iot/f2", "/dev/f2"), -EXDEV, "rename across mounts: EXDEV");
    sys_close(dfd);

    /* getdents64 on a big directory */
    sc2(SYS_mkdir, "/iot/big", 0755);
    enum { N = 600 };
    char name[64];
    int created = 0;
    for (int i = 0; i < N; i++) {
        fmt(name, sizeof name, "/iot/big/entry-%04d-with-a-longish-name", i);
        long f = sys_open(name, K_O_CREAT | K_O_WRONLY, 0644);
        if (f >= 0) { created++; sys_close(f); }
    }
    CHECK_EQ(created, N, "created 600 files");
    static unsigned char seen[N];
    memset(seen, 0, sizeof seen);
    dfd = sys_open("/iot/big", K_O_RDONLY | K_O_DIRECTORY, 0);
    static char dbuf[1000];   /* small buffer: many calls */
    int total = 0, dots = 0, bad = 0, calls = 0;
    long last_off = 0;
    for (;;) {
        long n = sc3(SYS_getdents64, dfd, dbuf, sizeof dbuf);
        if (n < 0) { bad++; break; }
        if (n == 0) break;
        calls++;
        for (long pos = 0; pos < n;) {
            struct k_dirent64 *d = (struct k_dirent64 *)(dbuf + pos);
            if (d->d_reclen % 8 || d->d_reclen < 20) { bad++; break; }
            if (!scmp(d->d_name, ".") || !scmp(d->d_name, "..")) dots++;
            else {
                int idx = -1;
                const char *p = d->d_name + 6;
                if (!mcmp(d->d_name, "entry-", 6)) idx = (p[0] - '0') * 1000 + (p[1] - '0') * 100 + (p[2] - '0') * 10 + (p[3] - '0');
                if (idx < 0 || idx >= N || seen[idx] || d->d_type != K_DT_REG) bad++;
                else seen[idx] = 1;
            }
            last_off = d->d_off;
            total++;
            pos += d->d_reclen;
        }
    }
    CHECK(calls > 10, "getdents64 needed many calls with a small buffer");
    CHECK_EQ(total, N + 2, "getdents64 returned every entry once, with . and ..");
    CHECK(dots == 2 && bad == 0, "getdents64 records well formed, no duplicates");
    CHECK_EQ(sc3(SYS_getdents64, dfd, dbuf, 10), 0, "getdents64 at end returns 0");
    CHECK_EQ(sys_lseek(dfd, 0, 0), 0, "rewinddir via lseek");
    CHECK_EQ(sc3(SYS_getdents64, dfd, dbuf, 10), -EINVAL, "getdents64 buffer too small: EINVAL");
    (void)last_off;
    long n1 = sc3(SYS_getdents64, dfd, dbuf, sizeof dbuf);
    CHECK(n1 > 0, "getdents64 after rewind");
    sys_close(dfd);
    for (int i = 0; i < N; i++) {
        fmt(name, sizeof name, "/iot/big/entry-%04d-with-a-longish-name", i);
        sc1(SYS_unlink, name);
    }
    CHECK_EQ(sc1(SYS_rmdir, "/iot/big"), 0, "removed 600 files and the directory");
}

static void test_unlink_open(void) {
    out("== unlink while open\n");
    struct k_statfs before, after;
    sc0(SYS_sync);
    sc2(SYS_statfs, "/", &before);
    long fd = sys_open("/iot/ghost", K_O_CREAT | K_O_RDWR, 0644);
    for (int i = 0; i < 64; i++) write_all((int)fd, big, 4096);   /* 256 KiB */
    CHECK_EQ(sc1(SYS_unlink, "/iot/ghost"), 0, "unlink open file succeeds");
    CHECK_EQ(sc2(SYS_access, "/iot/ghost", 0), -ENOENT, "name is gone");
    struct k_stat st;
    sc2(SYS_fstat, fd, &st);
    CHECK_EQ(st.st_nlink, 0, "fstat nlink 0 after unlink");
    CHECK_EQ(st.st_size, 262144, "data still there");
    sys_lseek(fd, 4096, 0);
    char b[16];
    sys_read((int)fd, b, 16);
    CHECK(!mcmp(b, big, 16), "unlinked file still readable");
    CHECK_EQ(sys_write((int)fd, "more", 4), 4, "unlinked file still writable");
    long fd2 = sc1(SYS_dup, fd);
    sys_close((int)fd);
    sys_lseek((int)fd2, 0, 0);
    CHECK_EQ(sys_read((int)fd2, b, 4), 4, "readable through dup after first close");
    sys_close((int)fd2);
    sc0(SYS_sync);
    sc2(SYS_statfs, "/", &after);
    CHECK((long)after.f_bfree >= (long)before.f_bfree - 2, "blocks freed after last close");
    /* rmdir of the cwd: allowed, getcwd then fails with ENOENT */
    sc2(SYS_mkdir, "/iot/gone", 0755);
    sc1(SYS_chdir, "/iot/gone");
    CHECK_EQ(sc1(SYS_rmdir, "/iot/gone"), 0, "rmdir own cwd succeeds");
    char cwd[64];
    CHECK_EQ(sc2(SYS_getcwd, cwd, sizeof cwd), -ENOENT, "getcwd of removed cwd: ENOENT");
    CHECK(sys_open("newfile", K_O_CREAT | K_O_WRONLY, 0644) < 0, "cannot create in removed cwd");
    sc1(SYS_chdir, "/");
}

/* ===================================================================================== */
static void test_dup_fcntl(void) {
    out("== dup / fcntl\n");
    long fd = sys_open("/iot/dupf", K_O_CREAT | K_O_RDWR | K_O_TRUNC, 0644);
    long d = sc1(SYS_dup, fd);
    CHECK(d > fd, "dup returns a new fd");
    sys_write((int)fd, "abc", 3);
    CHECK_EQ(sys_lseek((int)d, 0, 1), 3, "dup shares the offset");
    CHECK_EQ(sc2(SYS_dup2, fd, 20), 20, "dup2 to 20");
    CHECK_EQ(sc2(SYS_dup2, fd, fd), fd, "dup2 same fd returns it");
    CHECK_EQ(sc2(SYS_dup2, 99, 21), -EBADF, "dup2 bad oldfd");
    CHECK_EQ(sc3(SYS_dup3, fd, fd, 0), -EINVAL, "dup3 same fd: EINVAL");
    CHECK_EQ(sc3(SYS_dup3, fd, 21, 1), -EINVAL, "dup3 bad flags");
    CHECK_EQ(sc3(SYS_dup3, fd, 21, K_O_CLOEXEC), 21, "dup3 O_CLOEXEC");
    CHECK_EQ(sc2(SYS_fcntl, 21, K_F_GETFD), K_FD_CLOEXEC, "F_GETFD after dup3 O_CLOEXEC");
    CHECK_EQ(sc2(SYS_fcntl, 20, K_F_GETFD), 0, "dup2 clears FD_CLOEXEC");
    CHECK_EQ(sc3(SYS_fcntl, 20, K_F_SETFD, K_FD_CLOEXEC), 0, "F_SETFD");
    CHECK_EQ(sc2(SYS_fcntl, 20, K_F_GETFD), K_FD_CLOEXEC, "F_GETFD after F_SETFD");
    CHECK_EQ(sc2(SYS_fcntl, fd, K_F_GETFD), 0, "FD_CLOEXEC is per descriptor");
    CHECK_EQ(sc3(SYS_fcntl, fd, K_F_DUPFD, 30), 30, "F_DUPFD lowest >= 30");
    CHECK_EQ(sc3(SYS_fcntl, fd, K_F_DUPFD, 30), 31, "F_DUPFD next");
    CHECK_EQ(sc3(SYS_fcntl, fd, K_F_DUPFD_CLOEXEC, 30), 32, "F_DUPFD_CLOEXEC");
    CHECK_EQ(sc2(SYS_fcntl, 32, K_F_GETFD), 1, "F_DUPFD_CLOEXEC sets the flag");
    CHECK_EQ(sc3(SYS_fcntl, fd, K_F_DUPFD, -1), -EINVAL, "F_DUPFD negative");
    long fl = sc2(SYS_fcntl, fd, K_F_GETFL);
    CHECK_EQ(fl & K_O_ACCMODE, K_O_RDWR, "F_GETFL access mode");
    CHECK_EQ(sc3(SYS_fcntl, fd, K_F_SETFL, K_O_APPEND | K_O_NONBLOCK), 0, "F_SETFL");
    fl = sc2(SYS_fcntl, d, K_F_GETFL);
    CHECK((fl & K_O_APPEND) && (fl & K_O_NONBLOCK), "status flags shared by dup");
    sys_lseek((int)fd, 0, 0);
    sys_write((int)d, "Z", 1);
    CHECK_EQ(sys_lseek((int)fd, 0, 1), 4, "O_APPEND set by F_SETFL works");
    sc3(SYS_fcntl, fd, K_F_SETFL, 0);
    int on = 1;
    CHECK_EQ(sys_ioctl((int)fd, K_FIONBIO, &on), 0, "FIONBIO");
    CHECK(sc2(SYS_fcntl, fd, K_F_GETFL) & K_O_NONBLOCK, "FIONBIO set O_NONBLOCK");
    CHECK_EQ(sys_ioctl((int)fd, K_FIOCLEX, 0), 0, "FIOCLEX");
    CHECK_EQ(sc2(SYS_fcntl, fd, K_F_GETFD), 1, "FIOCLEX set FD_CLOEXEC");
    sys_ioctl((int)fd, K_FIONCLEX, 0);
    for (int i = 20; i <= 32; i++) sys_close(i);
    sys_close((int)d);
    sys_close((int)fd);
    /* dup2 redirection of stdout into a file */
    fd = sys_open("/iot/redir", K_O_CREAT | K_O_WRONLY | K_O_TRUNC, 0644);
    long saved = sc1(SYS_dup, 1);
    sys_dup2((int)fd, 1);
    sys_write(1, "redirected\n", 11);
    sys_dup2((int)saved, 1);
    sys_close((int)saved);
    sys_close((int)fd);
    char b[32];
    fd = sys_open("/iot/redir", K_O_RDONLY, 0);
    CHECK_EQ(sys_read((int)fd, b, sizeof b), 11, "dup2 redirection wrote to the file");
    sys_close((int)fd);
}

static void test_fork_sharing(void) {
    out("== fork sharing\n");
    long fd = sys_open("/iot/shared", K_O_CREAT | K_O_RDWR | K_O_TRUNC, 0644);
    sys_write((int)fd, "P1", 2);
    long pid = sys_fork();
    if (pid == 0) {
        sys_write((int)fd, "C1", 2);       /* continues at the shared offset */
        sys_exit(sys_lseek((int)fd, 0, 1) == 4 ? 0 : 1);
    }
    int st = wait_child((int)pid);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "child sees the shared offset");
    CHECK_EQ(sys_lseek((int)fd, 0, 1), 4, "parent offset moved by the child's write");
    sys_write((int)fd, "P2", 2);
    char b[8];
    CHECK_EQ(sc4(SYS_pread64, fd, b, 6, 0), 6, "pread shared file");
    CHECK(!mcmp(b, "P1C1P2", 6), "writes interleave in order through one offset");
    /* independent open: separate offset */
    pid = sys_fork();
    if (pid == 0) {
        long f2 = sys_open("/iot/shared", K_O_RDONLY, 0);
        sys_exit(sys_lseek((int)f2, 0, 1) == 0 ? 0 : 1);
    }
    st = wait_child((int)pid);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "separate open has its own offset");
    /* cwd and umask inherited, changes in the child stay there */
    sc1(SYS_chdir, "/iot");
    sc1(SYS_umask, 027);
    pid = sys_fork();
    if (pid == 0) {
        char c[32];
        sc2(SYS_getcwd, c, sizeof c);
        int ok = !scmp(c, "/iot") && sc1(SYS_umask, 0) == 027;
        sc1(SYS_chdir, "/");
        sys_exit(ok ? 0 : 1);
    }
    st = wait_child((int)pid);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "child inherits cwd and umask");
    char c[32];
    sc2(SYS_getcwd, c, sizeof c);
    CHECK(!scmp(c, "/iot") && sc1(SYS_umask, 022) == 027, "child's chdir/umask do not affect parent");
    sc1(SYS_chdir, "/");
    /* FD_CLOEXEC across exec: t_echo reports which fds are open */
    sc3(SYS_fcntl, fd, K_F_SETFD, K_FD_CLOEXEC);
    long fd2 = sc1(SYS_dup, fd);    /* no cloexec */
    int p[2];
    sys_pipe(p);
    pid = sys_fork();
    if (pid == 0) {
        sys_dup2(p[1], 1);
        sys_close(p[0]);
        sys_close(p[1]);
        char a1[16], a2[16];
        fmt(a1, sizeof a1, "%d", (int)fd);
        fmt(a2, sizeof a2, "%d", (int)fd2);
        char *av[] = { "t_echo", "-fds", a1, a2, 0 };
        sys_execve("/bin/t_echo", av, 0);
        sys_exit(99);
    }
    sys_close(p[1]);
    char r[64];
    memset(r, 0, sizeof r);
    read_full(p[0], r, sizeof r - 1);
    sys_close(p[0]);
    wait_child((int)pid);
    CHECK(!scmp(r, "closed open\n"), "exec closes FD_CLOEXEC descriptors only");
    if (scmp(r, "closed open\n")) out("   t_echo said: '%s'\n", r);
    sys_close((int)fd);
    sys_close((int)fd2);
}

/* ===================================================================================== */
static void test_pipes(void) {
    out("== pipes\n");
    int p[2];
    CHECK_EQ(sys_pipe(p), 0, "pipe");
    CHECK(p[0] >= 3 && p[1] == p[0] + 1, "pipe fds are the lowest free");
    struct k_stat st;
    sc2(SYS_fstat, p[0], &st);
    CHECK_EQ(st.st_mode & K_S_IFMT, K_S_IFIFO, "fstat pipe: S_IFIFO");
    CHECK_EQ(sys_write(p[1], "hello", 5), 5, "write to pipe");
    int n = 0;
    sys_ioctl(p[0], K_FIONREAD, &n);
    CHECK_EQ(n, 5, "FIONREAD on pipe");
    char b[16];
    CHECK_EQ(sys_read(p[0], b, 16), 5, "read returns what is there");
    sys_close(p[1]);
    CHECK_EQ(sys_read(p[0], b, 16), 0, "EOF after last writer closed");
    sys_close(p[0]);
    /* EPIPE with SIGPIPE ignored, and death by SIGPIPE by default */
    sys_pipe(p);
    sys_close(p[0]);
    sig_set(K_SIGPIPE, 1);
    CHECK_EQ(sys_write(p[1], "x", 1), -EPIPE, "write with no reader: EPIPE (SIGPIPE ignored)");
    sig_set(K_SIGPIPE, 0);
    long pid = sys_fork();
    if (pid == 0) { sys_write(p[1], "x", 1); sys_exit(0); }
    int stt = wait_child((int)pid);
    CHECK(WIFSIGNALED(stt) && WTERMSIG(stt) == K_SIGPIPE, "write with no reader kills with SIGPIPE");
    sys_close(p[1]);
    /* O_NONBLOCK */
    CHECK_EQ(sc2(SYS_pipe2, p, K_O_NONBLOCK | K_O_CLOEXEC), 0, "pipe2 O_NONBLOCK|O_CLOEXEC");
    CHECK_EQ(sc2(SYS_fcntl, p[0], K_F_GETFD), 1, "pipe2 O_CLOEXEC");
    CHECK_EQ(sys_read(p[0], b, 1), -EAGAIN, "nonblocking read of empty pipe: EAGAIN");
    long total = 0;
    for (;;) {
        long r = sys_write(p[1], big, 1000);
        if (r < 0) { CHECK_EQ(r, -EAGAIN, "nonblocking write to full pipe: EAGAIN"); break; }
        total += r;
    }
    CHECK(total >= 4096, "pipe buffers at least PIPE_BUF");
    out("   pipe capacity %ld bytes\n", total);
    /* 1000-byte writes are atomic: the last one did not fit. A write larger than PIPE_BUF
     * may be split: it takes whatever room is left. */
    long r = sys_write(p[1], big, 5000);
    CHECK_EQ(r, 16384 - total, "large nonblocking write fills the remaining room");
    CHECK_EQ(sys_write(p[1], big, 1), -EAGAIN, "full pipe: nonblocking write EAGAIN");
    sys_read(p[0], b, 10);
    CHECK_EQ(sys_write(p[1], big, 100), -EAGAIN, "atomic write (<=PIPE_BUF) waits for room for all of it");
    CHECK_EQ(sys_write(p[1], big, 10), 10, "a write that fits goes in");
    sys_close(p[0]);
    sys_close(p[1]);
    CHECK_EQ(sc2(SYS_pipe2, p, 0x1), -EINVAL, "pipe2 bad flags");
    CHECK_EQ(sc1(SYS_pipe, 8), -EFAULT, "pipe bad pointer: EFAULT");

    /* 1 MiB between two processes, with a checksum */
    sys_pipe(p);
    pid = sys_fork();
    if (pid == 0) {
        sys_close(p[0]);
        uint64_t s = 12345;
        static char chunk[3000];
        for (long sent = 0; sent < (1 << 20);) {
            size_t n2 = (size_t)(rnd(&s) % sizeof chunk) + 1;
            if (n2 > (size_t)((1 << 20) - sent)) n2 = (size_t)((1 << 20) - sent);
            for (size_t i = 0; i < n2; i++) chunk[i] = (char)((sent + (long)i) * 31 + 7);
            if (write_all(p[1], chunk, n2) < 0) sys_exit(1);
            sent += (long)n2;
        }
        sys_exit(0);
    }
    sys_close(p[1]);
    long got = 0, errs = 0, reads = 0;
    for (;;) {
        long k = sys_read(p[0], rbuf, 7777);
        if (k < 0) { errs++; break; }
        if (k == 0) break;
        for (long i = 0; i < k; i++) if (rbuf[i] != (char)((got + i) * 31 + 7)) errs++;
        got += k;
        reads++;
    }
    sys_close(p[0]);
    stt = wait_child((int)pid);
    CHECK_EQ(got, 1 << 20, "1 MiB through a pipe");
    CHECK(errs == 0 && WIFEXITED(stt) && WEXITSTATUS(stt) == 0, "checksum of every byte, writer ok");
    out("   %ld reads\n", reads);

    /* many writers: records of 100 bytes (< PIPE_BUF) must never interleave */
    sys_pipe(p);
    enum { W = 8, RECS = 500, RL = 100 };
    for (int w = 0; w < W; w++) {
        if (sys_fork() == 0) {
            sys_close(p[0]);
            char rec[RL];
            for (int i = 0; i < RECS; i++) {
                for (int k = 0; k < RL; k++) rec[k] = (char)('A' + w);
                rec[RL - 1] = '\n';
                if (sys_write(p[1], rec, RL) != RL) sys_exit(1);
            }
            sys_exit(0);
        }
    }
    sys_close(p[1]);
    long counts[W] = { 0 }, broken = 0;
    char rec[RL];
    for (;;) {
        long k = read_full(p[0], rec, RL);
        if (k == 0) break;
        if (k != RL) { broken++; break; }
        int w = rec[0] - 'A';
        int ok = w >= 0 && w < W && rec[RL - 1] == '\n';
        for (int i = 1; ok && i < RL - 1; i++) if (rec[i] != rec[0]) ok = 0;
        if (!ok) broken++;
        else counts[w]++;
    }
    sys_close(p[0]);
    int allok = 1;
    for (int w = 0; w < W; w++) {
        int s2 = 0;
        sys_wait4(-1, &s2, 0);
        if (counts[w] != RECS) allok = 0;
    }
    CHECK(broken == 0 && allok, "8 writers x 500 atomic records, none interleaved");
}

/* A two-process pipeline wired exactly like a shell does it:  t_echo hello pipes | t_upper */
static void test_pipeline(void) {
    out("== pipeline with exec\n");
    int p[2], q[2];
    sys_pipe(p);       /* echo -> upper */
    sys_pipe(q);       /* upper -> us */
    long a = sys_fork();
    if (a == 0) {
        sys_dup2(p[1], 1);
        sys_close(p[0]); sys_close(p[1]); sys_close(q[0]); sys_close(q[1]);
        char *av[] = { "t_echo", "hello", "pipes", 0 };
        sys_execve("/bin/t_echo", av, 0);
        sys_exit(127);
    }
    long b = sys_fork();
    if (b == 0) {
        sys_dup2(p[0], 0);
        sys_dup2(q[1], 1);
        sys_close(p[0]); sys_close(p[1]); sys_close(q[0]); sys_close(q[1]);
        char *av[] = { "t_upper", 0 };
        sys_execve("/bin/t_upper", av, 0);
        sys_exit(127);
    }
    /* the parent must close its copies of the write ends, or t_upper never sees EOF */
    sys_close(p[0]); sys_close(p[1]); sys_close(q[1]);
    char r[64];
    memset(r, 0, sizeof r);
    long n = read_full(q[0], r, sizeof r - 1);
    sys_close(q[0]);
    int sa = wait_child((int)a), sb = wait_child((int)b);
    CHECK(n == 12 && !scmp(r, "HELLO PIPES\n"), "echo | upper through two pipes");
    CHECK(WIFEXITED(sa) && WEXITSTATUS(sa) == 0 && WIFEXITED(sb) && WEXITSTATUS(sb) == 0,
          "both pipeline stages exit 0");
    CHECK_EQ(sys_execve("/iot", 0, 0), -EACCES, "execve a directory");
}

/* ===================================================================================== */
static void test_dev(void) {
    out("== /dev\n");
    char b[256];
    long fd = sys_open("/dev/null", K_O_RDWR, 0);
    CHECK(fd >= 0, "open /dev/null");
    CHECK_EQ(sys_read((int)fd, b, sizeof b), 0, "/dev/null reads EOF");
    CHECK_EQ(sys_write((int)fd, big, 100000), 100000, "/dev/null swallows writes");
    struct k_stat st;
    sc2(SYS_fstat, fd, &st);
    CHECK((st.st_mode & K_S_IFMT) == K_S_IFCHR && st.st_rdev == ((1 << 8) | 3), "/dev/null is char 1:3");
    sys_close((int)fd);
    fd = sys_open("/dev/zero", K_O_RDONLY, 0);
    memset(b, 1, sizeof b);
    CHECK_EQ(sys_read((int)fd, b, sizeof b), (long)sizeof b, "/dev/zero read");
    int zero = 1;
    for (size_t i = 0; i < sizeof b; i++) if (b[i]) zero = 0;
    CHECK(zero, "/dev/zero gives zeros");
    sys_close((int)fd);
    fd = sys_open("/dev/full", K_O_WRONLY, 0);
    CHECK_EQ(sys_write((int)fd, "x", 1), -ENOSPC, "/dev/full: ENOSPC");
    sys_close((int)fd);
    fd = sys_open("/dev/urandom", K_O_RDONLY, 0);
    uint64_t r1[4], r2[4];
    sys_read((int)fd, r1, sizeof r1);
    sys_read((int)fd, r2, sizeof r2);
    CHECK(mcmp(r1, r2, sizeof r1) && (r1[0] | r1[1]), "/dev/urandom varies");
    sys_close((int)fd);
    fd = sys_open("/dev/kmsg", K_O_WRONLY, 0);
    CHECK_EQ(sys_write((int)fd, "t_io: hello from /dev/kmsg", 26), 26, "write /dev/kmsg");
    sys_close((int)fd);
    fd = sys_open("/dev/tty", K_O_RDWR, 0);
    struct k_termios t;
    CHECK_EQ(sys_ioctl((int)fd, K_TCGETS, &t), 0, "/dev/tty is a terminal");
    sys_close((int)fd);
    /* getdents64 of /dev: types */
    long d = sys_open("/dev", K_O_RDONLY | K_O_DIRECTORY, 0);
    static char dbuf[4096];
    long n = sc3(SYS_getdents64, d, dbuf, sizeof dbuf);
    int chr = 0, blk = 0, null_seen = 0;
    char blkname[32] = "";
    for (long pos = 0; pos < n;) {
        struct k_dirent64 *e = (struct k_dirent64 *)(dbuf + pos);
        if (e->d_type == K_DT_CHR) chr++;
        if (e->d_type == K_DT_BLK) { if (!blk) fmt(blkname, sizeof blkname, "/dev/%s", e->d_name); blk++; }
        if (!scmp(e->d_name, "null")) null_seen = 1;
        pos += e->d_reclen;
    }
    sys_close((int)d);
    CHECK(chr >= 8 && blk >= 1 && null_seen, "getdents64 /dev: char and block types");
    sc2(SYS_stat, blkname, &st);
    CHECK_EQ(st.st_mode & K_S_IFMT, K_S_IFBLK, "block device node is S_IFBLK");
    fd = sys_open(blkname, K_O_RDONLY, 0);
    CHECK(fd >= 0, "open block device");
    uint64_t size = 0;
    CHECK_EQ(sys_ioctl((int)fd, K_BLKGETSIZE64, &size), 0, "BLKGETSIZE64");
    CHECK(size > 0 && sys_lseek((int)fd, 0, 2) == (long)size, "SEEK_END is the device size");
    sys_lseek((int)fd, 510, 0);
    unsigned char sig[2];
    CHECK_EQ(sys_read((int)fd, sig, 2), 2, "unaligned read from a block device");
    out("   %s: %lu bytes, bytes 510-511: %x %x\n", blkname, size, sig[0], sig[1]);
    sys_close((int)fd);
    /* the root filesystem's device must refuse raw writes while mounted */
    sys_kinfo(K36_KINFO_MOUNTS, kinfo_buf, sizeof kinfo_buf);
    const char *line = sstr(kinfo_buf, "\n");
    char dev[40] = "/dev/";
    if (line) { int i = 0; line++; while (line[i] && line[i] != ' ' && i < 30) { dev[5 + i] = line[i]; i++; } dev[5 + i] = 0; }
    fd = sys_open(dev, K_O_RDWR, 0);
    CHECK(fd >= 0, "open the root device read-write");
    CHECK_EQ(sys_write((int)fd, "x", 1), -EBUSY, "raw write to a mounted device: EBUSY");
    sys_close((int)fd);
    CHECK_EQ(sys_open("/dev/newfile", K_O_CREAT | K_O_WRONLY, 0644), -EPERM, "cannot create files in /dev");
    long k = sys_kinfo(K36_KINFO_BLOCKDEVS, kinfo_buf, sizeof kinfo_buf);
    CHECK(k > 0 && sstr(kinfo_buf, "k36fs") != 0, "k36_kinfo block devices");
    k = sys_kinfo(K36_KINFO_PCI, kinfo_buf, sizeof kinfo_buf);
    CHECK(k > 0 && sstr(kinfo_buf, "8086:") != 0, "k36_kinfo pci");
    k = sys_kinfo(K36_KINFO_MEMINFO, kinfo_buf, sizeof kinfo_buf);
    CHECK(k > 0 && sstr(kinfo_buf, "MemTotal:") != 0, "k36_kinfo meminfo");
    CHECK(sys_kinfo(K36_KINFO_MOUNTS, 0, 0) > 10, "k36_kinfo size query");
    CHECK_EQ(sys_kinfo(K36_KINFO_MOUNTS, (char *)16, 100), -EFAULT, "k36_kinfo bad buffer");
}

static void test_poll(void) {
    out("== poll\n");
    int p[2];
    sys_pipe(p);
    struct k_pollfd pf[3] = { { p[0], K_POLLIN, 0 }, { p[1], K_POLLOUT, 0 }, { 77, K_POLLIN, 0 } };
    long r = sc3(SYS_poll, pf, 3, 0);
    CHECK(r == 2 && pf[0].revents == 0 && (pf[1].revents & K_POLLOUT) && pf[2].revents == K_POLLNVAL,
          "poll: empty pipe not readable, writable, bad fd POLLNVAL");
    long t0 = now_ms();
    r = sc3(SYS_poll, pf, 1, 300);
    long dt = now_ms() - t0;
    CHECK(r == 0 && dt >= 250 && dt < 2000, "poll timeout ~300 ms");
    out("   timeout took %ld ms\n", dt);
    long pid = sys_fork();
    if (pid == 0) { msleep(200); sys_write(p[1], "x", 1); sys_exit(0); }
    t0 = now_ms();
    r = sc3(SYS_poll, pf, 1, 5000);
    dt = now_ms() - t0;
    CHECK(r == 1 && (pf[0].revents & K_POLLIN) && dt >= 100 && dt < 3000, "poll wakes when another process writes");
    wait_child((int)pid);
    sys_close(p[1]);
    char c;
    sys_read(p[0], &c, 1);
    r = sc3(SYS_poll, pf, 1, 1000);
    CHECK(r == 1 && (pf[0].revents & K_POLLHUP), "poll: POLLHUP when writers are gone");
    sys_close(p[0]);
    long fd = sys_open("/iot/f2", K_O_RDONLY, 0);
    struct k_pollfd pr = { (int)fd, K_POLLIN | K_POLLOUT, 0 };
    CHECK(sc3(SYS_poll, &pr, 1, -1) == 1 && (pr.revents & (K_POLLIN | K_POLLOUT)) == (K_POLLIN | K_POLLOUT),
          "regular files always ready");
    sys_close((int)fd);
    struct k_pollfd neg = { -1, K_POLLIN, 5 };
    CHECK(sc3(SYS_poll, &neg, 1, 0) == 0 && neg.revents == 0, "negative fd ignored");
    CHECK_EQ(sc3(SYS_poll, 8, 1, 0), -EFAULT, "poll bad pointer");
}

static void test_tty_ioctls(void) {
    out("== terminal ioctls\n");
    struct k_termios t;
    CHECK_EQ(sys_ioctl(0, K_TCGETS, &t), 0, "TCGETS on stdin");
    CHECK((t.c_lflag & (K_ICANON | K_ECHO | K_ISIG)) == (K_ICANON | K_ECHO | K_ISIG) &&
          (t.c_iflag & K_ICRNL) && (t.c_oflag & (K_OPOST | K_ONLCR)) == (K_OPOST | K_ONLCR),
          "default termios: ICANON ECHO ISIG ICRNL OPOST ONLCR");
    CHECK(t.c_cc[K_VINTR] == 3 && t.c_cc[K_VEOF] == 4 && t.c_cc[K_VERASE] == 0x7f && t.c_cc[K_VMIN] == 1,
          "default control characters");
    struct k_winsize ws;
    CHECK_EQ(sys_ioctl(1, K_TIOCGWINSZ, &ws), 0, "TIOCGWINSZ");
    CHECK(ws.ws_col >= 40 && ws.ws_row >= 10, "window size from the console");
    out("   window %ux%u\n", ws.ws_col, ws.ws_row);
    struct k_winsize ws2 = { 30, 100, 0, 0 }, ws3;
    sig_set(28, 1);   /* SIGWINCH: ignore */
    sys_ioctl(1, K_TIOCSWINSZ, &ws2);
    sys_ioctl(1, K_TIOCGWINSZ, &ws3);
    CHECK(ws3.ws_row == 30 && ws3.ws_col == 100, "TIOCSWINSZ");
    sys_ioctl(1, K_TIOCSWINSZ, &ws);
    int pg = 0;
    CHECK_EQ(sys_ioctl(0, K_TIOCGPGRP, &pg), 0, "TIOCGPGRP");
    CHECK_EQ(pg, sc0(SYS_getpgrp), "foreground group is ours (init)");
    int bad = -5;
    CHECK_EQ(sys_ioctl(0, K_TIOCSPGRP, &bad), -EINVAL, "TIOCSPGRP negative");
    int nr = -1;
    CHECK_EQ(sys_ioctl(0, K_FIONREAD, &nr), 0, "FIONREAD on tty");
    CHECK_EQ(sys_ioctl(0, 0x12345, &nr), -ENOTTY, "unknown ioctl: ENOTTY");
    CHECK_EQ(sys_ioctl(0, K_TCGETS, (void *)8), -EFAULT, "TCGETS bad pointer: EFAULT");
    struct k_stat st;
    sc2(SYS_fstat, 0, &st);
    CHECK_EQ(st.st_mode & K_S_IFMT, K_S_IFCHR, "fstat(0) is a character device");
    CHECK_EQ(sys_write(1, "", 0), 0, "zero-length tty write");
    CHECK_EQ(sys_write(2, "   stderr works\n", 16), 16, "write to stderr");
}

/* ===================================================================================== */
/* Interactive terminal tests: "@@ READY step" tells run_io_tests.py what to type. */

static struct k_termios saved_tio;

static void set_mode(int canon, int echo, int isig, int icrnl, int vmin, int vtime) {
    struct k_termios t = saved_tio;
    if (!canon) t.c_lflag &= ~(uint32_t)K_ICANON;
    if (!echo) t.c_lflag &= ~(uint32_t)(K_ECHO | K_ECHONL);
    if (!isig) t.c_lflag &= ~(uint32_t)K_ISIG;
    if (!icrnl) t.c_iflag &= ~(uint32_t)K_ICRNL;
    t.c_cc[K_VMIN] = (uint8_t)vmin;
    t.c_cc[K_VTIME] = (uint8_t)vtime;
    sys_ioctl(0, K_TCSETSW, &t);
}

static void show(const char *step, const char *b, long n) {
    char esc[256];
    int k = 0;
    for (long i = 0; i < n && k < 240; i++) {
        unsigned char c = (unsigned char)b[i];
        if (c >= 0x20 && c < 0x7f && c != '\\') esc[k++] = (char)c;
        else k += fmt(esc + k, 8, "\\x%02x", c);
    }
    esc[k] = 0;
    out("@@ GOT %s n=%ld [%s]\n", step, n, esc);
}

/* Print READY, read once, compare with the expected bytes. */
static void expect_read(const char *step, size_t cap, const char *want, long wantn) {
    char b[256];
    out("@@ READY %s\n", step);
    long n = sys_read(0, b, cap);
    show(step, b, n);
    CHECK(n == wantn && (n <= 0 || !mcmp(b, want, (size_t)n)), step);
}

/* SIGINT from the terminal reaches the foreground process group only. */
static void sigint_test(const char *step) {
    long a = sys_fork();
    if (a == 0) {
        sc2(SYS_setpgid, 0, 0);
        char b[16];
        for (;;) sys_read(0, b, sizeof b);     /* dies by SIGINT */
    }
    sc2(SYS_setpgid, a, a);
    long bpid = sys_fork();
    if (bpid == 0) { msleep(2500); sys_exit(42); }   /* background: our own group */
    msleep(100);
    int pg = (int)a;
    sys_ioctl(0, K_TIOCSPGRP, &pg);
    out("@@ READY %s\n", step);
    int sa = wait_child((int)a);
    int sb = wait_child((int)bpid);
    int mine = (int)sc0(SYS_getpgrp);
    sys_ioctl(0, K_TIOCSPGRP, &mine);
    CHECK(WIFSIGNALED(sa) && WTERMSIG(sa) == K_SIGINT, step);
    CHECK(WIFEXITED(sb) && WEXITSTATUS(sb) == 42, "background group not signalled");
}

static void test_tty_interactive(const char *how) {
    out("== interactive terminal (%s)\n", how);
    sys_ioctl(0, K_TCGETS, &saved_tio);
    int kbd = !scmp(how, "keyboard");
    char step[64];
#define STEP(name) (fmt(step, sizeof step, "%s-%s", how, name), step)
    expect_read(STEP("erase"), 100, "help me\n", 8);
    if (!kbd) {
        expect_read(STEP("kill"), 100, "ok\n", 3);
        expect_read(STEP("werase"), 100, "foo baz\n", 8);
        expect_read(STEP("partial-eof"), 100, "abc", 3);
        expect_read(STEP("lnext"), 100, "a\x03" "b\n", 4);
        /* two lines typed at once: one line per read */
        out("@@ READY %s\n", STEP("twolines"));
        char b[100];
        long n1 = sys_read(0, b, sizeof b);
        long n2 = sys_read(0, b + 10, sizeof b - 10);
        CHECK(n1 == 4 && !mcmp(b, "one\n", 4) && n2 == 4 && !mcmp(b + 10, "two\n", 4), step);
        /* a small buffer splits a line across reads */
        out("@@ READY %s\n", STEP("smallbuf"));
        long r1 = sys_read(0, b, 3), r2 = sys_read(0, b + 3, 3), r3 = sys_read(0, b + 6, 10);
        CHECK(r1 == 3 && r2 == 3 && r3 == 3 && !mcmp(b, "abcdefgh\n", 9), step);
    }
    expect_read(STEP("eof"), 100, "", 0);
    /* raw mode, VMIN=1 VTIME=0 */
    set_mode(0, 0, 0, 0, 1, 0);
    expect_read(STEP("raw-byte"), 100, kbd ? "q" : "q", 1);
    set_mode(0, 0, 0, 0, 3, 0);
    expect_read(STEP("raw-arrow"), 100, "\x1b[A", 3);
    if (!kbd) {
        set_mode(0, 0, 0, 0, 1, 0);
        expect_read(STEP("raw-cr"), 100, "\r", 1);
        /* VMIN=0 VTIME=0: never blocks */
        set_mode(0, 0, 0, 0, 0, 0);
        long t0 = now_ms();
        char b[8];
        long n = sys_read(0, b, sizeof b);
        CHECK(n == 0 && now_ms() - t0 < 200, "raw VMIN=0 VTIME=0 returns 0 at once");
        /* VMIN=0 VTIME=3: 0.3 s read timer */
        set_mode(0, 0, 0, 0, 0, 3);
        t0 = now_ms();
        n = sys_read(0, b, sizeof b);
        long dt = now_ms() - t0;
        CHECK(n == 0 && dt >= 250 && dt < 1500, "raw VMIN=0 VTIME=3 times out after ~300 ms");
        out("   VTIME=3 took %ld ms\n", dt);
        /* O_NONBLOCK on the terminal */
        set_mode(0, 0, 0, 0, 1, 0);
        sc3(SYS_fcntl, 0, K_F_SETFL, K_O_NONBLOCK);
        CHECK_EQ(sys_read(0, b, 1), -EAGAIN, "nonblocking tty read: EAGAIN");
        sc3(SYS_fcntl, 0, K_F_SETFL, 0);
        /* poll on the terminal in cbreak mode (ISIG still on) */
        set_mode(0, 0, 1, 1, 1, 0);
        struct k_pollfd pf = { 0, K_POLLIN, 0 };
        CHECK_EQ(sc3(SYS_poll, &pf, 1, 0), 0, "poll tty: nothing typed");
        out("@@ READY %s\n", STEP("poll"));
        n = sc3(SYS_poll, &pf, 1, 10000);
        CHECK(n == 1 && (pf.revents & K_POLLIN), step);
        int q = 0;
        sys_ioctl(0, K_FIONREAD, &q);
        CHECK_EQ(q, 1, "FIONREAD counts the typed byte");
        n = sys_read(0, b, 8);
        CHECK(n == 1 && b[0] == 'z', "read the byte poll announced");
    }
    sys_ioctl(0, K_TCSETSF, &saved_tio);   /* back to canonical, discard leftovers */
    sigint_test(STEP("sigint"));
    if (!kbd) {
        /* Ctrl+\ -> SIGQUIT */
        long a = sys_fork();
        if (a == 0) { sc2(SYS_setpgid, 0, 0); char b[4]; for (;;) sys_read(0, b, 4); }
        sc2(SYS_setpgid, a, a);
        msleep(100);
        int pg = (int)a;
        sys_ioctl(0, K_TIOCSPGRP, &pg);
        out("@@ READY %s\n", STEP("sigquit"));
        int sa = wait_child((int)a);
        int mine = (int)sc0(SYS_getpgrp);
        sys_ioctl(0, K_TIOCSPGRP, &mine);
        CHECK(WIFSIGNALED(sa) && WTERMSIG(sa) == K_SIGQUIT, step);
        /* a blocked tty read is interruptible: SIGINT handler-less child dies, parent's
         * read with ISIG off sees ^C as a byte */
        set_mode(1, 1, 0, 1, 1, 0);
        expect_read(STEP("noisig"), 100, "\x03\n", 2);
        sys_ioctl(0, K_TCSETSF, &saved_tio);
    }
#undef STEP
}

/* ===================================================================================== */
static int run(const char *path, char **argv, int quiet) {
    long pid = sys_fork();
    if (pid == 0) {
        if (quiet) {
            long n = sys_open("/dev/null", K_O_RDWR, 0);
            sys_dup2((int)n, 0); sys_dup2((int)n, 1); sys_dup2((int)n, 2);
            if (n > 2) sys_close((int)n);
        }
        char *env[] = { "PATH=/bin", "HOME=/", "TERM=vt100", 0 };
        sys_execve(path, argv, env);
        out("FAIL exec %s\n", path);
        sys_exit(127);
    }
    return wait_child((int)pid);
}

static void test_musl(void) {
    out("== musl programs\n");
    const char *progs[] = { "/bin/m_stdio", "/bin/m_dirent", "/bin/m_termios", 0 };
    for (int i = 0; progs[i]; i++) {
        char *av[] = { (char *)progs[i], 0 };
        int st = run(progs[i], av, 0);
        char name[64];
        fmt(name, sizeof name, "%s exits 0", progs[i]);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, name);
    }
}

static void test_leaks(void) {
    out("== reference counting / leaks\n");
    char *av[] = { "t_stress", "cycles", "200", 0 };
    run("/bin/t_stress", av, 1);              /* warm-up: heap and page caches grow */
    long files0 = kinfo_val("open_files"), mem0 = kinfo_val("mem_free_kb");
    long t0 = now_ms();
    char *av2[] = { "t_stress", "cycles", "3000", 0 };
    int st = run("/bin/t_stress", av2, 0);
    long dt = now_ms() - t0;
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "3000 fork/open/pipe/dup/exit cycles");
    long files1 = kinfo_val("open_files"), mem1 = kinfo_val("mem_free_kb");
    out("   %ld ms; open files %ld -> %ld; free memory %ld KiB -> %ld KiB\n", dt, files0, files1, mem0, mem1);
    CHECK_EQ(files1, files0, "open file descriptions back to baseline");
    CHECK(mem1 >= mem0 - 256, "free memory back to baseline (within 256 KiB)");
}

static long read_progress(void) {
    char b[24];
    memset(b, 0, sizeof b);
    long fd = sys_open("/fuzzprog", K_O_RDONLY, 0);
    if (fd < 0) return 0;
    sys_read((int)fd, b, sizeof b - 1);
    sys_close((int)fd);
    long v = 0;
    for (char *p = b; *p >= '0' && *p <= '9'; p++) v = v * 10 + (*p - '0');
    sc1(SYS_unlink, "/fuzzprog");
    return v;
}

#define FUZZ_CALLS 250
static void test_fuzz(long rounds) {
    out("== fuzzing (%ld rounds of up to %d calls)\n", rounds, FUZZ_CALLS);
    sc2(SYS_mkdir, "/fuzz", 0755);
    long files0 = kinfo_val("open_files");
    long done = 0, killed = 0, crashed = 0;
    for (long seed = 1; seed <= rounds; seed++) {
        long pid = sys_fork();
        if (pid == 0) {
            long n = sys_open("/dev/null", K_O_RDWR, 0);
            sys_dup2((int)n, 0); sys_dup2((int)n, 1); sys_dup2((int)n, 2);
            if (n > 2) sys_close((int)n);
            sc1(SYS_chdir, "/fuzz");
            char s[24], c[24];
            fmt(s, sizeof s, "%ld", seed);
            fmt(c, sizeof c, "%d", FUZZ_CALLS);
            char *av[] = { "t_stress", "fuzz", s, c, 0 };
            sys_execve("/bin/t_stress", av, 0);
            sys_exit(127);
        }
        int st = 0;
        long t0 = now_ms();
        for (;;) {
            long r = sys_wait4((int)pid, &st, WNOHANG);
            if (r == pid) break;
            if (now_ms() - t0 > 5000) {     /* blocked on a pipe it made itself, say */
                sys_kill((int)pid, 9);
                wait_child((int)pid);
                st = 9;
                killed++;
                break;
            }
            msleep(20);
        }
        done += read_progress();
        if (!(WIFEXITED(st) && WEXITSTATUS(st) == 0) && st != 9) crashed++;
        if (seed % 10 == 0) out("   round %ld: %ld calls so far, %ld rounds stopped by timeout, %ld died\n",
                                seed, done, killed, crashed);
    }
    char *av[] = { "t_stress", "cleanfuzz", 0 };
    run("/bin/t_stress", av, 1);
    out("   fuzz: %ld calls, %ld rounds stopped by timeout, %ld rounds died by a signal\n", done, killed, crashed);
    CHECK(done >= 3000, "several thousand random I/O system calls without a kernel panic");
    long files1 = kinfo_val("open_files");
    CHECK_EQ(files1, files0, "no description leaked by the fuzzer");
    sys_ioctl(0, K_TCSETSF, &saved_tio);
}

static void test_umount(void) {
    out("== umount / mount\n");
    char dev[32] = "";
    sys_kinfo(K36_KINFO_MOUNTS, kinfo_buf, sizeof kinfo_buf);
    const char *line = sstr(kinfo_buf, "\n");
    if (line) { int i = 0; line++; while (line[i] && line[i] != ' ' && i < 30) { dev[i] = line[i]; i++; } dev[i] = 0; }
    sc1(SYS_chdir, "/");
    long fd = sys_open("/iot/f2", K_O_RDONLY, 0);
    CHECK_EQ(sc2(SYS_umount2, "/", 0), -EBUSY, "umount with an open file: EBUSY");
    sys_close((int)fd);
    fd = sys_open("/dev/null", K_O_RDONLY, 0);
    CHECK_EQ(sc2(SYS_umount2, "/", 0), -EBUSY, "umount with an open device node: EBUSY");
    sys_close((int)fd);
    CHECK_EQ(sc2(SYS_umount2, "/iot", 0), -EINVAL, "umount a non-mount-point: EINVAL");
    long r = sc2(SYS_umount2, "/", 0);
    CHECK_EQ(r, 0, "umount / once everything is closed");
    if (r == 0) {
        CHECK_EQ(sys_open("/iot/f2", K_O_RDONLY, 0), -ENODEV, "no filesystem after umount");
        char src[40];
        fmt(src, sizeof src, "/dev/%s", dev);
        CHECK_EQ(sc5(SYS_mount, src, "/", "k36fs", 0, 0), 0, "mount it again");
        CHECK_EQ(sc2(SYS_access, "/iot/f2", 0), 0, "files are back");
        CHECK_EQ(sc2(SYS_access, "/dev/null", 0), 0, "devfs is back on /dev");
    }
    CHECK_EQ(sc5(SYS_mount, "/dev/nosuchdisk", "/mnt", "k36fs", 0, 0), -ENOENT, "mount missing device");
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    out("t_io: I/O subsystem tests, pid %ld\n", sys_getpid());
    struct k_stat st;
    if (sc2(SYS_stat, "/iot/persist", &st) == 0) {
        /* second boot of the persistence test */
        char b[64];
        memset(b, 0, sizeof b);
        long fd = sys_open("/iot/persist", K_O_RDONLY, 0);
        long n = sys_read((int)fd, b, sizeof b - 1);
        sys_close((int)fd);
        CHECK(n == 22 && !scmp(b, "survives a reboot 1234"), "persistence across reboot");
        sc1(SYS_unlink, "/iot/persist");
        out("IOTEST DONE pass=%d fail=%d\n", t_pass, t_fail);
        return t_fail ? 1 : 0;
    }
    sys_ioctl(0, K_TCGETS, &saved_tio);
    test_files();
    test_errors();
    test_dirs();
    test_unlink_open();
    test_dup_fcntl();
    test_fork_sharing();
    test_pipes();
    test_pipeline();
    test_dev();
    test_poll();
    test_tty_ioctls();
    out("@@ INTERACTIVE?\n");
    char ans[8];
    long n = sys_read(0, ans, sizeof ans);    /* the driver answers "y" or "n" */
    if (n > 0 && ans[0] == 'y') {
        test_tty_interactive("serial");
        test_tty_interactive("keyboard");
    }
    test_musl();
    test_leaks();
    test_fuzz(40);
    test_umount();
    long fd = sys_open("/iot/persist", K_O_CREAT | K_O_WRONLY | K_O_TRUNC, 0644);
    sys_write((int)fd, "survives a reboot 1234", 22);
    sys_close((int)fd);
    sc0(SYS_sync);
    out("IOTEST DONE pass=%d fail=%d\n", t_pass, t_fail);
    return t_fail ? 1 : 0;
}
