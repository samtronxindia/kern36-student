/* tracefmt - decode kern36 trace events into text (see tracefmt.h). */
#include <stdio.h>
#include <string.h>
#include "tracefmt.h"

/* ---- system call names: generated from the kernel's X-macro ------------------------- */

struct sysname { int nr; const char *name; };
static const struct sysname names[] = {
#define SYSCALL(nr, name, owner) { nr, #name },
#include "../../kernel/include/kernel/syscall_list.h"
#undef SYSCALL
};
#define NNAMES ((int)(sizeof names / sizeof names[0]))

const char *tf_syscall_name(int nr) {
    int lo = 0, hi = NNAMES;            /* the list is sorted by number */
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (names[mid].nr == nr) return names[mid].name;
        if (names[mid].nr < nr) lo = mid + 1; else hi = mid;
    }
    return NULL;
}

int tf_syscall_number(const char *name) {
    for (int i = 0; i < NNAMES; i++)
        if (!strcmp(names[i].name, name)) return names[i].nr;
    return -1;
}

int tf_syscall_count(void) { return NNAMES; }

int tf_syscall_at(int i, int *nr, const char **name) {
    if (i < 0 || i >= NNAMES) return -1;
    *nr = names[i].nr;
    *name = names[i].name;
    return 0;
}

/* ---- a tiny string builder ------------------------------------------------------------ */

struct sb { char *buf; size_t cap, len; };

static void sb_add(struct sb *b, const char *s) {
    size_t n = strlen(s);
    if (b->cap && b->len + 1 < b->cap) {
        size_t room = b->cap - 1 - b->len;
        memcpy(b->buf + b->len, s, n < room ? n : room);
        b->buf[b->len + (n < room ? n : room)] = 0;
    }
    b->len += n;
}

static void sb_printf_u(struct sb *b, const char *fmt, unsigned long long v) {
    char t[32];
    snprintf(t, sizeof t, fmt, v);
    sb_add(b, t);
}

static void sb_printf_d(struct sb *b, const char *fmt, long long v) {
    char t[32];
    snprintf(t, sizeof t, fmt, v);
    sb_add(b, t);
}

static size_t sb_done(struct sb *b) {
    if (b->cap) b->buf[b->len < b->cap ? b->len : b->cap - 1] = 0;
    return b->len < b->cap ? b->len : (b->cap ? b->cap - 1 : 0);
}

/* ---- tables (Linux x86_64 values) ---------------------------------------------------- */

struct errinfo { int e; const char *name, *msg; };
static const struct errinfo errs[] = {
    {1, "EPERM", "Operation not permitted"}, {2, "ENOENT", "No such file or directory"},
    {3, "ESRCH", "No such process"}, {4, "EINTR", "Interrupted system call"},
    {5, "EIO", "Input/output error"}, {6, "ENXIO", "No such device or address"},
    {7, "E2BIG", "Argument list too long"}, {8, "ENOEXEC", "Exec format error"},
    {9, "EBADF", "Bad file descriptor"}, {10, "ECHILD", "No child processes"},
    {11, "EAGAIN", "Resource temporarily unavailable"}, {12, "ENOMEM", "Cannot allocate memory"},
    {13, "EACCES", "Permission denied"}, {14, "EFAULT", "Bad address"},
    {15, "ENOTBLK", "Block device required"}, {16, "EBUSY", "Device or resource busy"},
    {17, "EEXIST", "File exists"}, {18, "EXDEV", "Invalid cross-device link"},
    {19, "ENODEV", "No such device"}, {20, "ENOTDIR", "Not a directory"},
    {21, "EISDIR", "Is a directory"}, {22, "EINVAL", "Invalid argument"},
    {23, "ENFILE", "Too many open files in system"}, {24, "EMFILE", "Too many open files"},
    {25, "ENOTTY", "Inappropriate ioctl for device"}, {26, "ETXTBSY", "Text file busy"},
    {27, "EFBIG", "File too large"}, {28, "ENOSPC", "No space left on device"},
    {29, "ESPIPE", "Illegal seek"}, {30, "EROFS", "Read-only file system"},
    {31, "EMLINK", "Too many links"}, {32, "EPIPE", "Broken pipe"},
    {33, "EDOM", "Numerical argument out of domain"}, {34, "ERANGE", "Numerical result out of range"},
    {35, "EDEADLK", "Resource deadlock avoided"}, {36, "ENAMETOOLONG", "File name too long"},
    {37, "ENOLCK", "No locks available"}, {38, "ENOSYS", "Function not implemented"},
    {39, "ENOTEMPTY", "Directory not empty"}, {40, "ELOOP", "Too many levels of symbolic links"},
    {61, "ENODATA", "No data available"}, {62, "ETIME", "Timer expired"},
    {75, "EOVERFLOW", "Value too large for defined data type"},
    {88, "ENOTSOCK", "Socket operation on non-socket"}, {90, "EMSGSIZE", "Message too long"},
    {95, "EOPNOTSUPP", "Operation not supported"},
    {97, "EAFNOSUPPORT", "Address family not supported by protocol"},
    {98, "EADDRINUSE", "Address already in use"}, {99, "EADDRNOTAVAIL", "Cannot assign requested address"},
    {101, "ENETUNREACH", "Network is unreachable"}, {103, "ECONNABORTED", "Software caused connection abort"},
    {104, "ECONNRESET", "Connection reset by peer"}, {106, "EISCONN", "Transport endpoint is already connected"},
    {107, "ENOTCONN", "Transport endpoint is not connected"}, {110, "ETIMEDOUT", "Connection timed out"},
    {111, "ECONNREFUSED", "Connection refused"}, {113, "EHOSTUNREACH", "No route to host"},
    {114, "EALREADY", "Operation already in progress"}, {115, "EINPROGRESS", "Operation now in progress"},
};

const char *tf_errno_name(int e) {
    for (size_t i = 0; i < sizeof errs / sizeof errs[0]; i++) if (errs[i].e == e) return errs[i].name;
    return NULL;
}

const char *tf_errno_msg(int e) {
    for (size_t i = 0; i < sizeof errs / sizeof errs[0]; i++) if (errs[i].e == e) return errs[i].msg;
    return "Unknown error";
}

static const char *const signames[32] = {
    0, "SIGHUP", "SIGINT", "SIGQUIT", "SIGILL", "SIGTRAP", "SIGABRT", "SIGBUS", "SIGFPE",
    "SIGKILL", "SIGUSR1", "SIGSEGV", "SIGUSR2", "SIGPIPE", "SIGALRM", "SIGTERM", "SIGSTKFLT",
    "SIGCHLD", "SIGCONT", "SIGSTOP", "SIGTSTP", "SIGTTIN", "SIGTTOU", "SIGURG", "SIGXCPU",
    "SIGXFSZ", "SIGVTALRM", "SIGPROF", "SIGWINCH", "SIGIO", "SIGPWR", "SIGSYS",
};

const char *tf_signal_name(int sig) {
    return sig > 0 && sig < 32 ? signames[sig] : NULL;
}

struct flag { uint64_t bit; const char *name; };

/* Append the names of the bits set in v; leftover bits in hex. "0" if nothing is set. */
static void add_flags(struct sb *b, uint64_t v, const struct flag *t, size_t n, int any) {
    for (size_t i = 0; i < n; i++) {
        if (t[i].bit && (v & t[i].bit) == t[i].bit) {
            if (any) sb_add(b, "|");
            sb_add(b, t[i].name);
            v &= ~t[i].bit;
            any = 1;
        }
    }
    if (v || !any) {
        if (any) sb_add(b, "|");
        sb_printf_u(b, "%#llx", v);
    }
}

static const struct flag open_bits[] = {
    {04010000, "O_SYNC"}, {020200000, "O_TMPFILE"}, {0100, "O_CREAT"}, {0200, "O_EXCL"},
    {0400, "O_NOCTTY"}, {01000, "O_TRUNC"}, {02000, "O_APPEND"}, {04000, "O_NONBLOCK"},
    {010000, "O_DSYNC"}, {020000, "O_ASYNC"}, {040000, "O_DIRECT"}, {0100000, "O_LARGEFILE"},
    {0200000, "O_DIRECTORY"}, {0400000, "O_NOFOLLOW"}, {01000000, "O_NOATIME"},
    {02000000, "O_CLOEXEC"}, {010000000, "O_PATH"},
};

static void add_open_flags(struct sb *b, uint64_t f) {
    static const char *const acc[4] = { "O_RDONLY", "O_WRONLY", "O_RDWR", "O_ACCMODE" };
    sb_add(b, acc[f & 3]);
    f &= ~3ULL;
    if (f) add_flags(b, f, open_bits, sizeof open_bits / sizeof open_bits[0], 1);
}

size_t tf_open_flags(char *buf, size_t cap, uint64_t flags) {
    struct sb b = { buf, cap, 0 };
    add_open_flags(&b, flags);
    return sb_done(&b);
}

static const struct flag prot_bits[] = { {1, "PROT_READ"}, {2, "PROT_WRITE"}, {4, "PROT_EXEC"} };
static void add_prot(struct sb *b, uint64_t p) {
    if (!p) sb_add(b, "PROT_NONE");
    else add_flags(b, p, prot_bits, 3, 0);
}

size_t tf_mmap_prot(char *buf, size_t cap, uint64_t prot) {
    struct sb b = { buf, cap, 0 };
    add_prot(&b, prot);
    return sb_done(&b);
}

static const struct flag map_bits[] = {
    {0x01, "MAP_SHARED"}, {0x02, "MAP_PRIVATE"}, {0x10, "MAP_FIXED"}, {0x20, "MAP_ANONYMOUS"},
    {0x100, "MAP_GROWSDOWN"}, {0x800, "MAP_DENYWRITE"}, {0x1000, "MAP_EXECUTABLE"},
    {0x2000, "MAP_LOCKED"}, {0x4000, "MAP_NORESERVE"}, {0x8000, "MAP_POPULATE"},
    {0x10000, "MAP_NONBLOCK"}, {0x20000, "MAP_STACK"}, {0x40000, "MAP_HUGETLB"},
    {0x100000, "MAP_FIXED_NOREPLACE"},
};

size_t tf_mmap_flags(char *buf, size_t cap, uint64_t flags) {
    struct sb b = { buf, cap, 0 };
    add_flags(&b, flags, map_bits, sizeof map_bits / sizeof map_bits[0], 0);
    return sb_done(&b);
}

static const struct flag access_bits[] = { {4, "R_OK"}, {2, "W_OK"}, {1, "X_OK"} };
static const struct flag wait_bits[] = {
    {1, "WNOHANG"}, {2, "WUNTRACED"}, {8, "WCONTINUED"}, {0x40000000, "__WALL"},
    {0x80000000, "__WCLONE"},
};
static const struct flag at_bits[] = {
    {0x100, "AT_SYMLINK_NOFOLLOW"}, {0x200, "AT_REMOVEDIR"}, {0x400, "AT_SYMLINK_FOLLOW"},
    {0x800, "AT_NO_AUTOMOUNT"}, {0x1000, "AT_EMPTY_PATH"},
};

struct named { long v; const char *name; };
static const char *lookup(const struct named *t, size_t n, long v) {
    for (size_t i = 0; i < n; i++) if (t[i].v == v) return t[i].name;
    return NULL;
}
static const struct named whences[] = {
    {0, "SEEK_SET"}, {1, "SEEK_CUR"}, {2, "SEEK_END"}, {3, "SEEK_DATA"}, {4, "SEEK_HOLE"},
};
static const struct named hows[] = { {0, "SIG_BLOCK"}, {1, "SIG_UNBLOCK"}, {2, "SIG_SETMASK"} };
static const struct named fcntls[] = {
    {0, "F_DUPFD"}, {1, "F_GETFD"}, {2, "F_SETFD"}, {3, "F_GETFL"}, {4, "F_SETFL"},
    {5, "F_GETLK"}, {6, "F_SETLK"}, {7, "F_SETLKW"}, {1030, "F_DUPFD_CLOEXEC"},
};
static const struct named ioctls[] = {
    {0x5401, "TCGETS"}, {0x5402, "TCSETS"}, {0x5403, "TCSETSW"}, {0x5404, "TCSETSF"},
    {0x540E, "TIOCSCTTY"}, {0x540F, "TIOCGPGRP"}, {0x5410, "TIOCSPGRP"},
    {0x5413, "TIOCGWINSZ"}, {0x5414, "TIOCSWINSZ"}, {0x541B, "FIONREAD"},
    {0x5421, "FIONBIO"}, {0x5422, "TIOCNOTTY"}, {0x5451, "FIOCLEX"},
};
static const struct named clocks[] = {
    {0, "CLOCK_REALTIME"}, {1, "CLOCK_MONOTONIC"}, {2, "CLOCK_PROCESS_CPUTIME_ID"},
    {3, "CLOCK_THREAD_CPUTIME_ID"}, {4, "CLOCK_MONOTONIC_RAW"}, {5, "CLOCK_REALTIME_COARSE"},
    {6, "CLOCK_MONOTONIC_COARSE"}, {7, "CLOCK_BOOTTIME"},
};
#define NT(t) (sizeof t / sizeof t[0])

/* ---- argument formats ------------------------------------------------------------------
 * One letter per argument:
 *   d int        l long       u unsigned   x hex        p pointer (NULL or hex)
 *   f fd (AT_FDCWD)           s C string (captured at entry)
 *   b buffer the call reads (captured at entry; its length is the next argument)
 *   B buffer the call fills (captured at exit; shown only if the call succeeded)
 *   o open flags  m mode (octal; for open/openat only with O_CREAT)  P mmap prot
 *   M mmap flags  S signal     A access mode W whence     H sigprocmask how
 *   F fcntl cmd   I ioctl request            w wait options a AT_* flags  c clock id
 * The return value is decimal unless the third field says 'x' (an address) or 'o'. */
struct sysfmt { const char *name; const char *args; char ret; };
static const struct sysfmt fmts[] = {
    {"read", "fBu", 0}, {"write", "fbu", 0}, {"open", "som", 0}, {"close", "f", 0},
    {"stat", "sp", 0}, {"fstat", "fp", 0}, {"lstat", "sp", 0}, {"poll", "pud", 0},
    {"lseek", "flW", 0}, {"mmap", "pxPMfx", 'x'}, {"mprotect", "pxP", 0}, {"munmap", "px", 0},
    {"brk", "p", 'x'}, {"rt_sigaction", "Sppu", 0}, {"rt_sigprocmask", "Hppu", 0},
    {"rt_sigreturn", "", 0}, {"ioctl", "fIp", 0}, {"pread64", "fBul", 0},
    {"pwrite64", "fbul", 0}, {"readv", "fpd", 0}, {"writev", "fpd", 0}, {"access", "sA", 0},
    {"pipe", "p", 0}, {"select", "dpppp", 0}, {"sched_yield", "", 0}, {"mremap", "pxxxp", 'x'},
    {"madvise", "pxd", 0}, {"dup", "f", 0}, {"dup2", "ff", 0}, {"pause", "", 0},
    {"nanosleep", "pp", 0}, {"alarm", "u", 0}, {"getpid", "", 0}, {"socket", "ddd", 0},
    {"connect", "fpd", 0}, {"accept", "fpp", 0}, {"sendto", "fbuxpd", 0},
    {"recvfrom", "fBuxpp", 0}, {"shutdown", "fd", 0}, {"bind", "fpd", 0}, {"listen", "fd", 0},
    {"getsockname", "fpp", 0}, {"getpeername", "fpp", 0}, {"setsockopt", "fddpd", 0},
    {"getsockopt", "fddpp", 0}, {"clone", "xpppp", 0}, {"fork", "", 0}, {"vfork", "", 0},
    {"execve", "spp", 0}, {"exit", "d", 0}, {"wait4", "dpwp", 0}, {"kill", "dS", 0},
    {"uname", "p", 0}, {"fcntl", "fFx", 0}, {"fsync", "f", 0}, {"fdatasync", "f", 0},
    {"truncate", "sl", 0}, {"ftruncate", "fl", 0}, {"getdents", "fpu", 0}, {"getcwd", "Bu", 0},
    {"chdir", "s", 0}, {"fchdir", "f", 0}, {"rename", "ss", 0}, {"mkdir", "sm", 0},
    {"rmdir", "s", 0}, {"creat", "sm", 0}, {"link", "ss", 0}, {"unlink", "s", 0},
    {"symlink", "ss", 0}, {"readlink", "sBu", 0}, {"chmod", "sm", 0}, {"fchmod", "fm", 0},
    {"chown", "sdd", 0}, {"fchown", "fdd", 0}, {"lchown", "sdd", 0}, {"umask", "m", 'o'},
    {"gettimeofday", "pp", 0}, {"getrlimit", "dp", 0}, {"getrusage", "dp", 0},
    {"sysinfo", "p", 0}, {"times", "p", 0}, {"getuid", "", 0}, {"getgid", "", 0},
    {"setuid", "d", 0}, {"setgid", "d", 0}, {"geteuid", "", 0}, {"getegid", "", 0},
    {"setpgid", "dd", 0}, {"getppid", "", 0}, {"getpgrp", "", 0}, {"setsid", "", 0},
    {"setreuid", "dd", 0}, {"setregid", "dd", 0}, {"getgroups", "dp", 0},
    {"setgroups", "dp", 0}, {"setresuid", "ddd", 0}, {"getresuid", "ppp", 0},
    {"setresgid", "ddd", 0}, {"getresgid", "ppp", 0}, {"getpgid", "d", 0}, {"getsid", "d", 0},
    {"sigaltstack", "pp", 0}, {"mknod", "smx", 0}, {"statfs", "sp", 0}, {"fstatfs", "fp", 0},
    {"getpriority", "dd", 0}, {"setpriority", "ddd", 0}, {"arch_prctl", "xx", 0},
    {"setrlimit", "dp", 0}, {"chroot", "s", 0}, {"sync", "", 0}, {"settimeofday", "pp", 0},
    {"mount", "sssxp", 0}, {"umount2", "sx", 0}, {"reboot", "xxxp", 0}, {"gettid", "", 0},
    {"tkill", "dS", 0}, {"time", "p", 0}, {"futex", "pdxpp", 0}, {"set_tid_address", "p", 0},
    {"getdents64", "fpu", 0}, {"clock_settime", "cp", 0}, {"clock_gettime", "cp", 0},
    {"clock_getres", "cp", 0}, {"clock_nanosleep", "cxpp", 0}, {"exit_group", "d", 0},
    {"tgkill", "ddS", 0}, {"openat", "fsom", 0}, {"mkdirat", "fsm", 0}, {"mknodat", "fsmx", 0},
    {"fchownat", "fsdda", 0}, {"newfstatat", "fspa", 0}, {"unlinkat", "fsa", 0},
    {"renameat", "fsfs", 0}, {"linkat", "fsfsa", 0}, {"symlinkat", "sfs", 0},
    {"readlinkat", "fsBu", 0}, {"fchmodat", "fsm", 0}, {"faccessat", "fsA", 0},
    {"pselect6", "dppppp", 0}, {"ppoll", "pupp", 0}, {"set_robust_list", "pu", 0},
    {"utimensat", "fspa", 0}, {"dup3", "ffo", 0}, {"pipe2", "po", 0}, {"prlimit64", "ddpp", 0},
    {"renameat2", "fsfsx", 0}, {"getrandom", "pux", 0}, {"statx", "fsaxp", 0},
    {"faccessat2", "fsAa", 0}, {"sendmsg", "fpx", 0}, {"recvmsg", "fpx", 0},
    /* kern36 extensions */
    {"k36_procinfo", "dp", 0}, {"k36_kinfo", "dpu", 0}, {"k36_netinfo", "dpu", 0},
    {"k36_vtop", "dxp", 0}, {"k36_ptdump", "xpl", 0}, {"k36_labtest", "ddl", 0},
    {"k36_vmstat", "p", 0}, {"k36_uptime_ms", "", 0}, {"k36_getprocname", "dpu", 0},
    {"k36_syscount", "", 0}, {"k36_schedtrace", "dpl", 0}, {"k36_watch", "dpl", 0},
    {"k36_trace_ctl", "dpl", 0}, {"k36_trace_read", "pdl", 0},
};

static const struct sysfmt *find_fmt(const char *name) {
    if (!name) return NULL;
    for (size_t i = 0; i < NT(fmts); i++) if (!strcmp(fmts[i].name, name)) return &fmts[i];
    return NULL;
}

/* ---- formatting --------------------------------------------------------------------- */

static void add_bytes(struct sb *b, const char *d, int len, int trunc) {
    sb_add(b, "\"");
    for (int i = 0; i < len; i++) {
        unsigned char c = (unsigned char)d[i];
        char t[8];
        switch (c) {
        case '\n': sb_add(b, "\\n"); break;
        case '\t': sb_add(b, "\\t"); break;
        case '\r': sb_add(b, "\\r"); break;
        case '"': sb_add(b, "\\\""); break;
        case '\\': sb_add(b, "\\\\"); break;
        default:
            if (c >= 32 && c < 127) { t[0] = (char)c; t[1] = 0; }
            else snprintf(t, sizeof t, "\\x%02x", c);
            sb_add(b, t);
        }
    }
    sb_add(b, "\"");
    if (trunc) sb_add(b, "...");
}

size_t tf_format_bytes(char *buf, size_t cap, const char *data, int len, int trunc) {
    struct sb b = { buf, cap, 0 };
    add_bytes(&b, data, len, trunc);
    return sb_done(&b);
}

static void add_ptr(struct sb *b, uint64_t v) {
    if (!v) sb_add(b, "NULL");
    else sb_printf_u(b, "%#llx", v);
}

static void add_named(struct sb *b, const struct named *t, size_t n, long v) {
    const char *s = lookup(t, n, v);
    if (s) sb_add(b, s); else sb_printf_d(b, "%lld", v);
}

/* Captured data of argument i of event e, if any. */
static int has_data(const struct k36_trace_event *e, int i) {
    return e && (e->flags & K36TR_F_DATA) && e->u.sys.data_arg == i;
}

static void add_arg(struct sb *b, char type, int i, uint64_t v, const struct k36_trace_event *en,
                    const struct k36_trace_event *ex, const char *name) {
    switch (type) {
    case 'd': sb_printf_d(b, "%lld", (long long)(int32_t)v); break;
    case 'l': sb_printf_d(b, "%lld", (long long)v); break;
    case 'u': sb_printf_u(b, "%llu", v); break;
    case 'x': sb_printf_u(b, "%#llx", v); break;
    case 'p': add_ptr(b, v); break;
    case 'f':
        if ((int32_t)v == -100) sb_add(b, "AT_FDCWD");
        else sb_printf_d(b, "%lld", (long long)(int32_t)v);
        break;
    case 's': case 'b':
        if (has_data(en, i)) add_bytes(b, en->u.sys.data, en->u.sys.data_len, en->flags & K36TR_F_TRUNC);
        else add_ptr(b, v);
        break;
    case 'B':
        if (ex && ex->u.ret.ret >= 0 && has_data(ex, i))
            add_bytes(b, ex->u.ret.data, ex->u.ret.data_len, ex->flags & K36TR_F_TRUNC);
        else add_ptr(b, v);
        break;
    case 'o': add_open_flags(b, v); break;
    case 'm': sb_printf_u(b, "%#llo", v); break;
    case 'P': add_prot(b, v); break;
    case 'M': add_flags(b, v, map_bits, NT(map_bits), 0); break;
    case 'S': {
        const char *s = tf_signal_name((int)v);
        if (s) sb_add(b, s); else sb_printf_d(b, "%lld", (long long)(int32_t)v);
        break;
    }
    case 'A':
        if (!v) sb_add(b, "F_OK"); else add_flags(b, v, access_bits, NT(access_bits), 0);
        break;
    case 'W': add_named(b, whences, NT(whences), (long)v); break;
    case 'H': add_named(b, hows, NT(hows), (long)v); break;
    case 'F': add_named(b, fcntls, NT(fcntls), (long)v); break;
    case 'I': {
        const char *s = lookup(ioctls, NT(ioctls), (long)(uint32_t)v);
        if (s) sb_add(b, s); else sb_printf_u(b, "%#llx", v);
        break;
    }
    case 'w': if (!v) sb_add(b, "0"); else add_flags(b, v, wait_bits, NT(wait_bits), 0); break;
    case 'a':
        if (!v) sb_add(b, "0");
        else if (name && !strncmp(name, "faccessat", 9) && v == 0x200) sb_add(b, "AT_EACCESS");
        else add_flags(b, v, at_bits, NT(at_bits), 0);
        break;
    case 'c': add_named(b, clocks, NT(clocks), (long)v); break;
    default: sb_printf_u(b, "%#llx", v); break;
    }
}

size_t tf_format_call(char *buf, size_t cap, const struct k36_trace_event *en,
                      const struct k36_trace_event *ex) {
    struct sb b = { buf, cap, 0 };
    int nr = en->u.sys.nr;
    const char *name = tf_syscall_name(nr);
    if (name) sb_add(&b, name);
    else sb_printf_d(&b, "syscall_%lld", nr);
    sb_add(&b, "(");
    const struct sysfmt *f = find_fmt(name);
    const char *args = f ? f->args : "xxxxxx";   /* unknown: all six registers in hex */
    for (int i = 0; args[i] && i < 6; i++) {
        uint64_t v = en->u.sys.args[i];
        /* open/openat: the mode is meaningful (and printed) only with O_CREAT/O_TMPFILE */
        if (args[i] == 'm' && i > 0 && args[i - 1] == 'o' && !(en->u.sys.args[i - 1] & (0100 | 020000000)))
            break;
        if (i) sb_add(&b, ", ");
        add_arg(&b, args[i], i, v, en, ex, name);
    }
    sb_add(&b, ")");
    return sb_done(&b);
}

size_t tf_format_ret(char *buf, size_t cap, int nr, int64_t ret) {
    struct sb b = { buf, cap, 0 };
    const struct sysfmt *f = find_fmt(tf_syscall_name(nr));
    if (ret < 0 && ret >= -4095) {
        int e = (int)-ret;
        const char *n = tf_errno_name(e);
        sb_add(&b, "-1 ");
        if (n) sb_add(&b, n); else sb_printf_d(&b, "E%lld", e);
        sb_add(&b, " (");
        sb_add(&b, tf_errno_msg(e));
        sb_add(&b, ")");
    } else if (f && f->ret == 'x') {
        sb_printf_u(&b, "%#llx", (uint64_t)ret);
    } else if (f && f->ret == 'o') {
        sb_printf_u(&b, "%#llo", (uint64_t)ret);
    } else {
        sb_printf_d(&b, "%lld", (long long)ret);
    }
    return sb_done(&b);
}

/* ---- interrupts and exceptions --------------------------------------------------------- */

static const char *const exc_names[32][2] = {
    {"#DE", "divide error"}, {"#DB", "debug"}, {"NMI", "non-maskable interrupt"},
    {"#BP", "breakpoint"}, {"#OF", "overflow"}, {"#BR", "bound range"},
    {"#UD", "invalid opcode"}, {"#NM", "device not available"}, {"#DF", "double fault"},
    {0, 0}, {"#TS", "invalid TSS"}, {"#NP", "segment not present"},
    {"#SS", "stack-segment fault"}, {"#GP", "general protection"}, {"#PF", "page fault"},
    {0, 0}, {"#MF", "x87 floating point"}, {"#AC", "alignment check"},
    {"#MC", "machine check"}, {"#XM", "SIMD floating point"}, {"#VE", "virtualization"},
    {"#CP", "control protection"},
};

const char *tf_exception_mnemonic(unsigned v) { return v < 32 ? exc_names[v][0] : NULL; }

const char *tf_vector_name(unsigned v) {
    if (v < 32) return exc_names[v][1] ? exc_names[v][1] : "exception";
    if (v == K36TR_TIMER_VECTOR) return "timer";
    if (v == 0xFE) return "lapic-error";
    if (v == 0xFF) return "spurious";
    if (v < 0x30) return "legacy-pic";
    if (v < 0x40) {                     /* ISA IRQ n through the IOAPIC (core.h VEC_ISA_BASE) */
        switch (v - 0x30) {
        case 1: return "keyboard";
        case 3: return "serial-com2";
        case 4: return "serial-com1";
        case 8: return "rtc";
        case 12: return "mouse";
        case 14: case 15: return "ide";
        default: return "isa";
        }
    }
    if (v <= 0xEF) return "device";     /* irq_alloc_vector: MSI or an ACPI GSI */
    return "local";
}

size_t tf_pf_error(char *buf, size_t cap, uint64_t err, int with_mode) {
    struct sb b = { buf, cap, 0 };
    /* Intel SDM Vol. 3A 4.7: P (bit 0), W/R (1), U/S (2), RSVD (3), I/D (4) */
    sb_add(&b, (err & 16) ? "exec" : (err & 2) ? "write" : "read");
    sb_add(&b, (err & 1) ? ", protection" : ", not present");
    if (err & 8) sb_add(&b, ", reserved bit");
    if (with_mode) sb_add(&b, (err & 4) ? ", user" : ", kernel");
    return sb_done(&b);
}

size_t tf_wait_status(char *buf, size_t cap, int st) {
    struct sb b = { buf, cap, 0 };
    if ((st & 0x7f) == 0) {
        sb_printf_d(&b, "exited with %lld", (st >> 8) & 0xff);
    } else {
        const char *s = tf_signal_name(st & 0x7f);
        sb_add(&b, "killed by ");
        if (s) sb_add(&b, s); else sb_printf_d(&b, "signal %lld", st & 0x7f);
        if (st & 0x80) sb_add(&b, " (core dumped)");
    }
    return sb_done(&b);
}
