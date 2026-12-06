/* sys.c - thin wrappers: one C function per system call, converting -errno to errno. */
#include <unistd.h>
#include <sched.h>
#include <fcntl.h>
#include <errno.h>
#include <stdarg.h>
#include <signal.h>
#include <poll.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <sys/utsname.h>
#include <sys/statfs.h>
#include <sys/sysinfo.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/uio.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <k36.h>
#include <termios.h>
#include "internal.h"

#define R(x) return __sys_ret(x)

long syscall(long nr, ...) {
    va_list ap;
    va_start(ap, nr);
    long a = va_arg(ap, long), b = va_arg(ap, long), c = va_arg(ap, long);
    long d = va_arg(ap, long), e = va_arg(ap, long), f = va_arg(ap, long);
    va_end(ap);
    R(__sc6(nr, a, b, c, d, e, f));
}

ssize_t read(int fd, void *buf, size_t n) { R(__sc3(SYS_read, fd, buf, n)); }
ssize_t write(int fd, const void *buf, size_t n) { R(__sc3(SYS_write, fd, buf, n)); }
ssize_t pread(int fd, void *buf, size_t n, off_t off) { R(__sc4(SYS_pread64, fd, buf, n, off)); }
ssize_t pwrite(int fd, const void *buf, size_t n, off_t off) { R(__sc4(SYS_pwrite64, fd, buf, n, off)); }
ssize_t readv(int fd, const struct iovec *iov, int n) { R(__sc3(SYS_readv, fd, iov, n)); }
ssize_t writev(int fd, const struct iovec *iov, int n) { R(__sc3(SYS_writev, fd, iov, n)); }
int close(int fd) { return (int)__sys_ret(__sc1(SYS_close, fd)); }
off_t lseek(int fd, off_t off, int whence) { R(__sc3(SYS_lseek, fd, off, whence)); }

int open(const char *path, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, mode_t);
        va_end(ap);
    }
    return (int)__sys_ret(__sc3(SYS_open, path, flags, mode));
}
int openat(int dirfd, const char *path, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, mode_t);
        va_end(ap);
    }
    return (int)__sys_ret(__sc4(SYS_openat, dirfd, path, flags, mode));
}
int creat(const char *path, mode_t mode) { return open(path, O_WRONLY | O_CREAT | O_TRUNC, mode); }
int fcntl(int fd, int cmd, ...) {
    va_list ap;
    va_start(ap, cmd);
    long arg = va_arg(ap, long);
    va_end(ap);
    return (int)__sys_ret(__sc3(SYS_fcntl, fd, cmd, arg));
}
int ioctl(int fd, unsigned long req, ...) {
    va_list ap;
    va_start(ap, req);
    long arg = va_arg(ap, long);
    va_end(ap);
    return (int)__sys_ret(__sc3(SYS_ioctl, fd, req, arg));
}
int poll(struct pollfd *fds, nfds_t n, int timeout) { return (int)__sys_ret(__sc3(SYS_poll, fds, n, timeout)); }

int pipe(int fds[2]) { return (int)__sys_ret(__sc1(SYS_pipe, fds)); }
int pipe2(int fds[2], int flags) { return (int)__sys_ret(__sc2(SYS_pipe2, fds, flags)); }
int dup(int fd) { return (int)__sys_ret(__sc1(SYS_dup, fd)); }
int dup2(int fd, int newfd) { return (int)__sys_ret(__sc2(SYS_dup2, fd, newfd)); }
int dup3(int fd, int newfd, int flags) { return (int)__sys_ret(__sc3(SYS_dup3, fd, newfd, flags)); }

pid_t fork(void) {
    if (__libc_threaded && __libc_fork_hook) return __libc_fork_hook();  /* pthread.c */
    return (pid_t)__sys_ret(__sc0(SYS_fork));
}
/* vfork() is fork(): a C wrapper cannot return into a shared stack safely, and copying is
 * cheap enough for kern36's small programs. */
pid_t vfork(void) { return fork(); }
int execve(const char *path, char *const argv[], char *const envp[]) {
    return (int)__sys_ret(__sc3(SYS_execve, path, argv, envp));
}
pid_t wait4(pid_t pid, int *status, int options, struct rusage *ru) {
    return (pid_t)__sys_ret(__sc4(SYS_wait4, pid, status, options, ru));
}
pid_t waitpid(pid_t pid, int *status, int options) { return wait4(pid, status, options, 0); }
pid_t wait(int *status) { return wait4(-1, status, 0, 0); }

pid_t getpid(void) { return (pid_t)__sc0(SYS_getpid); }
int sched_yield(void) { return (int)__sys_ret(__sc0(SYS_sched_yield)); }   /* <sched.h> */
pid_t getppid(void) { return (pid_t)__sc0(SYS_getppid); }
pid_t gettid(void) { return (pid_t)__sc0(SYS_gettid); }
pid_t getpgrp(void) { return (pid_t)__sys_ret(__sc0(SYS_getpgrp)); }
pid_t getpgid(pid_t pid) { return (pid_t)__sys_ret(__sc1(SYS_getpgid, pid)); }
int setpgid(pid_t pid, pid_t pgid) { return (int)__sys_ret(__sc2(SYS_setpgid, pid, pgid)); }
pid_t getsid(pid_t pid) { return (pid_t)__sys_ret(__sc1(SYS_getsid, pid)); }
pid_t setsid(void) { return (pid_t)__sys_ret(__sc0(SYS_setsid)); }
uid_t getuid(void) { return (uid_t)__sc0(SYS_getuid); }
uid_t geteuid(void) { return (uid_t)__sc0(SYS_geteuid); }
gid_t getgid(void) { return (gid_t)__sc0(SYS_getgid); }
gid_t getegid(void) { return (gid_t)__sc0(SYS_getegid); }
int setuid(uid_t uid) { return (int)__sys_ret(__sc1(SYS_setuid, uid)); }
int setgid(gid_t gid) { return (int)__sys_ret(__sc1(SYS_setgid, gid)); }
int setreuid(uid_t r, uid_t e) { R(__sc2(SYS_setreuid, (long)(int)r, (long)(int)e)); }
int setregid(gid_t r, gid_t e) { R(__sc2(SYS_setregid, (long)(int)r, (long)(int)e)); }
int setresuid(uid_t r, uid_t e, uid_t s) { R(__sc3(SYS_setresuid, (long)(int)r, (long)(int)e, (long)(int)s)); }
int setresgid(gid_t r, gid_t e, gid_t s) { R(__sc3(SYS_setresgid, (long)(int)r, (long)(int)e, (long)(int)s)); }
int getresuid(uid_t *r, uid_t *e, uid_t *s) { R(__sc3(SYS_getresuid, r, e, s)); }
int getresgid(gid_t *r, gid_t *e, gid_t *s) { R(__sc3(SYS_getresgid, r, e, s)); }
int getgroups(int size, gid_t list[]) { R(__sc2(SYS_getgroups, size, list)); }
int setgroups(size_t size, const gid_t *list) { R(__sc2(SYS_setgroups, size, list)); }
int seteuid(uid_t e) { return setresuid((uid_t)-1, e, (uid_t)-1); }
int setegid(gid_t e) { return setresgid((gid_t)-1, e, (gid_t)-1); }

pid_t tcgetpgrp(int fd) {
    int pg;
    if (ioctl(fd, TIOCGPGRP, &pg) < 0) return -1;
    return pg;
}
int tcsetpgrp(int fd, pid_t pg) {
    int v = pg;
    return ioctl(fd, TIOCSPGRP, &v);
}
pid_t tcgetsid(int fd) {
    int s;
    if (ioctl(fd, TIOCGSID, &s) < 0) return -1;
    return s;
}

int chdir(const char *path) { return (int)__sys_ret(__sc1(SYS_chdir, path)); }
int fchdir(int fd) { return (int)__sys_ret(__sc1(SYS_fchdir, fd)); }
/* The raw getcwd returns the length including the NUL; the C function returns buf. */
char *getcwd(char *buf, size_t size) {
    if (!buf || !size) { errno = EINVAL; return 0; }
    long r = __sys_ret(__sc2(SYS_getcwd, buf, size));
    return r < 0 ? 0 : buf;
}
int unlink(const char *path) { return (int)__sys_ret(__sc1(SYS_unlink, path)); }
int rmdir(const char *path) { return (int)__sys_ret(__sc1(SYS_rmdir, path)); }
int link(const char *a, const char *b) { return (int)__sys_ret(__sc2(SYS_link, a, b)); }
int symlink(const char *a, const char *b) { return (int)__sys_ret(__sc2(SYS_symlink, a, b)); }
ssize_t readlink(const char *path, char *buf, size_t n) { R(__sc3(SYS_readlink, path, buf, n)); }
int access(const char *path, int mode) { return (int)__sys_ret(__sc2(SYS_access, path, mode)); }
int faccessat(int d, const char *path, int mode, int flags) { R(__sc4(SYS_faccessat, d, path, mode, flags)); }
int rename(const char *a, const char *b) { return (int)__sys_ret(__sc2(SYS_rename, a, b)); }
int chown(const char *p, uid_t u, gid_t g) { return (int)__sys_ret(__sc3(SYS_chown, p, u, g)); }
int lchown(const char *p, uid_t u, gid_t g) { return (int)__sys_ret(__sc3(SYS_lchown, p, u, g)); }
int fchown(int fd, uid_t u, gid_t g) { return (int)__sys_ret(__sc3(SYS_fchown, fd, u, g)); }
int fchownat(int d, const char *p, uid_t u, gid_t g, int fl) { R(__sc5(SYS_fchownat, d, p, u, g, fl)); }
int truncate(const char *p, off_t len) { return (int)__sys_ret(__sc2(SYS_truncate, p, len)); }
int ftruncate(int fd, off_t len) { return (int)__sys_ret(__sc2(SYS_ftruncate, fd, len)); }
int fsync(int fd) { return (int)__sys_ret(__sc1(SYS_fsync, fd)); }
int fdatasync(int fd) { return (int)__sys_ret(__sc1(SYS_fdatasync, fd)); }
void sync(void) { __sc0(SYS_sync); }

int stat(const char *path, struct stat *st) { return (int)__sys_ret(__sc2(SYS_stat, path, st)); }
int lstat(const char *path, struct stat *st) { return (int)__sys_ret(__sc2(SYS_lstat, path, st)); }
int fstat(int fd, struct stat *st) { return (int)__sys_ret(__sc2(SYS_fstat, fd, st)); }
int fstatat(int dirfd, const char *path, struct stat *st, int flags) {
    return (int)__sys_ret(__sc4(SYS_newfstatat, dirfd, path, st, flags));
}
int mkdir(const char *path, mode_t mode) { return (int)__sys_ret(__sc2(SYS_mkdir, path, mode)); }
int chmod(const char *path, mode_t mode) { return (int)__sys_ret(__sc2(SYS_chmod, path, mode)); }
int fchmod(int fd, mode_t mode) { return (int)__sys_ret(__sc2(SYS_fchmod, fd, mode)); }
mode_t umask(mode_t mask) { return (mode_t)__sc1(SYS_umask, mask); }
int utimensat(int dirfd, const char *path, const struct timespec t[2], int flags) {
    return (int)__sys_ret(__sc4(SYS_utimensat, dirfd, path, t, flags));
}
int futimens(int fd, const struct timespec t[2]) { return utimensat(fd, 0, t, 0); }
int statfs(const char *path, struct statfs *b) { return (int)__sys_ret(__sc2(SYS_statfs, path, b)); }
int fstatfs(int fd, struct statfs *b) { return (int)__sys_ret(__sc2(SYS_fstatfs, fd, b)); }

void *mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off) {
    long r = __sc6(SYS_mmap, (long)addr, (long)len, prot, flags, fd, off);
    if (r < 0 && r > -4096) { errno = (int)-r; return MAP_FAILED; }
    return (void *)r;
}
int munmap(void *addr, size_t len) { return (int)__sys_ret(__sc2(SYS_munmap, addr, len)); }
int mprotect(void *addr, size_t len, int prot) { return (int)__sys_ret(__sc3(SYS_mprotect, addr, len, prot)); }
int madvise(void *addr, size_t len, int adv) { return (int)__sys_ret(__sc3(SYS_madvise, addr, len, adv)); }

/* brk: the raw system call returns the new break (or the old one on failure). */
static char *cur_brk;
int brk(void *addr) {
    char *r = (char *)__sc1(SYS_brk, addr);
    cur_brk = r;
    if (r < (char *)addr) { errno = ENOMEM; return -1; }
    return 0;
}
void *sbrk(long inc) {
    if (!cur_brk) cur_brk = (char *)__sc1(SYS_brk, 0);
    char *old = cur_brk;
    if (inc == 0) return old;
    if (brk(old + inc) < 0) return (void *)-1;
    return old;
}

int kill(pid_t pid, int sig) { return (int)__sys_ret(__sc2(SYS_kill, pid, sig)); }
int killpg(pid_t pg, int sig) { return kill(-pg, sig); }
int pause(void) { return (int)__sys_ret(__sc0(SYS_pause)); }
int uname(struct utsname *u) { return (int)__sys_ret(__sc1(SYS_uname, u)); }
int sethostname(const char *name, size_t len) { R(__sc2(SYS_sethostname, name, len)); }
int sysinfo(struct sysinfo *s) { return (int)__sys_ret(__sc1(SYS_sysinfo, s)); }
int getrlimit(int res, struct rlimit *r) { return (int)__sys_ret(__sc2(SYS_getrlimit, res, r)); }
ssize_t getrandom(void *buf, size_t n, unsigned flags) { R(__sc3(SYS_getrandom, buf, n, flags)); }
int mount(const char *src, const char *target, const char *type, unsigned long flags, const void *data) {
    return (int)__sys_ret(__sc5(SYS_mount, src, target, type, flags, data));
}
int umount2(const char *target, int flags) { return (int)__sys_ret(__sc2(SYS_umount2, target, flags)); }
int umount(const char *target) { return umount2(target, 0); }
int reboot(int cmd) {
    return (int)__sys_ret(__sc4(SYS_reboot, 0xfee1dead, 672274793, cmd, 0));
}

time_t time(time_t *t) {
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) < 0) return -1;
    if (t) *t = ts.tv_sec;
    return ts.tv_sec;
}
int clock_gettime(clockid_t id, struct timespec *ts) { return (int)__sys_ret(__sc2(SYS_clock_gettime, id, ts)); }
int clock_settime(clockid_t id, const struct timespec *ts) { R(__sc2(SYS_clock_settime, id, ts)); }
int settimeofday(const struct timeval *tv, const void *tz) { R(__sc2(SYS_settimeofday, tv, tz)); }
int gettimeofday(struct timeval *tv, void *tz) {
    (void)tz;
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) < 0) return -1;
    if (tv) { tv->tv_sec = ts.tv_sec; tv->tv_usec = ts.tv_nsec / 1000; }
    return 0;
}
int nanosleep(const struct timespec *req, struct timespec *rem) {
    return (int)__sys_ret(__sc2(SYS_nanosleep, req, rem));
}
/* clock_nanosleep returns the error number instead of setting errno (POSIX). */
int clock_nanosleep(clockid_t id, int flags, const struct timespec *req, struct timespec *rem) {
    long r = __sc4(SYS_clock_nanosleep, id, flags, req, rem);
    return r < 0 ? (int)-r : 0;
}
clock_t clock(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) < 0) return -1;
    return ts.tv_sec * 1000000L + ts.tv_nsec / 1000;
}
unsigned sleep(unsigned s) {
    struct timespec req = { s, 0 }, rem = { 0, 0 };
    if (nanosleep(&req, &rem) < 0) return (unsigned)rem.tv_sec + (rem.tv_nsec > 0);
    return 0;
}
int usleep(useconds_t us) {
    struct timespec req = { us / 1000000, (long)(us % 1000000) * 1000 };
    return nanosleep(&req, 0);
}

int isatty(int fd) {
    struct termios t;
    long r = __sc3(SYS_ioctl, fd, TCGETS, &t); /* only terminals answer TCGETS */
    if (r == 0) return 1;
    errno = r == -ENOSYS || r == -EINVAL ? ENOTTY : (int)-r;
    return 0;
}

/* ---- kern36 extensions ---------------------------------------------------------------- */
int k36_procinfo(int index, struct k36_procinfo *out) {
    return (int)__sys_ret(__sc2(SYS_k36_procinfo, index, out));
}
long k36_kinfo(int what, char *buf, size_t cap) { R(__sc3(SYS_k36_kinfo, what, buf, cap)); }
