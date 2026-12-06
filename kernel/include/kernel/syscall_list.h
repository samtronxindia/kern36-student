/* The system call table, as an X-macro: SYSCALL(number, name, owner).
 *
 * ABI (FROZEN): Linux x86_64. Entry by the `syscall` instruction; number in RAX; arguments in
 * RDI, RSI, RDX, R10, R8, R9; result in RAX, negative errno on failure (-1..-4095); RCX and
 * R11 are clobbered. Numbers, argument meanings, flag values, structure layouts (struct stat,
 * linux_dirent64, termios, timespec, utsname, sigaction, ...) and errno values are those of
 * Linux x86_64, for the subset implemented, so that statically linked Linux programs that stay
 * inside the subset run unmodified, and kern36 programs can be tested on a Linux host.
 * Anything not listed returns -ENOSYS. Numbers >= 1000 are kern36 extensions.
 *
 * Every handler has the uniform signature  long sys_<name>(long,long,long,long,long,long)
 * and casts its own arguments. Owner P = process core, I = I/O subsystem, N = networking,
 * T = tracing. Weak -ENOSYS defaults for all of them live in kernel/syscall/table.c, so the
 * kernel links while handlers are being written; a strong definition anywhere overrides the
 * default. */
SYSCALL(0, read, I)            SYSCALL(1, write, I)          SYSCALL(2, open, I)
SYSCALL(3, close, I)           SYSCALL(4, stat, I)           SYSCALL(5, fstat, I)
SYSCALL(6, lstat, I)           SYSCALL(7, poll, I)           SYSCALL(8, lseek, I)
SYSCALL(9, mmap, P)            SYSCALL(10, mprotect, P)      SYSCALL(11, munmap, P)
SYSCALL(12, brk, P)            SYSCALL(13, rt_sigaction, P)  SYSCALL(14, rt_sigprocmask, P)
SYSCALL(15, rt_sigreturn, P)   SYSCALL(16, ioctl, I)         SYSCALL(17, pread64, I)
SYSCALL(18, pwrite64, I)       SYSCALL(19, readv, I)         SYSCALL(20, writev, I)
SYSCALL(21, access, I)         SYSCALL(22, pipe, I)          SYSCALL(24, sched_yield, P)
SYSCALL(28, madvise, P)        SYSCALL(32, dup, I)           SYSCALL(33, dup2, I)
SYSCALL(34, pause, P)          SYSCALL(35, nanosleep, P)     SYSCALL(39, getpid, P)
/* networking (owner N; kernel/net/socket.c) */
SYSCALL(41, socket, N)         SYSCALL(42, connect, N)       SYSCALL(43, accept, N)
SYSCALL(44, sendto, N)         SYSCALL(45, recvfrom, N)      SYSCALL(46, sendmsg, N)
SYSCALL(47, recvmsg, N)        SYSCALL(48, shutdown, N)      SYSCALL(49, bind, N)
SYSCALL(50, listen, N)         SYSCALL(51, getsockname, N)   SYSCALL(52, getpeername, N)
SYSCALL(53, socketpair, N)     SYSCALL(54, setsockopt, N)    SYSCALL(55, getsockopt, N)
SYSCALL(56, clone, P)          /* threads: kernel/proc/thread.c */
SYSCALL(57, fork, P)           SYSCALL(58, vfork, P)         SYSCALL(59, execve, P)
SYSCALL(60, exit, P)           SYSCALL(61, wait4, P)         SYSCALL(62, kill, P)
SYSCALL(63, uname, P)          SYSCALL(72, fcntl, I)         SYSCALL(74, fsync, I)
SYSCALL(75, fdatasync, I)      SYSCALL(76, truncate, I)      SYSCALL(77, ftruncate, I)
SYSCALL(79, getcwd, I)         SYSCALL(80, chdir, I)         SYSCALL(81, fchdir, I)
SYSCALL(82, rename, I)         SYSCALL(83, mkdir, I)         SYSCALL(84, rmdir, I)
SYSCALL(85, creat, I)          SYSCALL(86, link, I)          SYSCALL(87, unlink, I)
SYSCALL(88, symlink, I)        SYSCALL(89, readlink, I)      SYSCALL(90, chmod, I)
SYSCALL(91, fchmod, I)         SYSCALL(92, chown, I)         SYSCALL(93, fchown, I)
SYSCALL(94, lchown, I)         SYSCALL(95, umask, I)         SYSCALL(96, gettimeofday, P)
SYSCALL(97, getrlimit, P)      SYSCALL(99, sysinfo, P)       SYSCALL(102, getuid, P)
SYSCALL(104, getgid, P)        SYSCALL(105, setuid, P)       SYSCALL(106, setgid, P)
SYSCALL(107, geteuid, P)       SYSCALL(108, getegid, P)      SYSCALL(109, setpgid, P)
SYSCALL(110, getppid, P)       SYSCALL(111, getpgrp, P)      SYSCALL(112, setsid, P)
SYSCALL(113, setreuid, P)      SYSCALL(114, setregid, P)     SYSCALL(115, getgroups, P)
SYSCALL(116, setgroups, P)     SYSCALL(117, setresuid, P)    SYSCALL(118, getresuid, P)
SYSCALL(119, setresgid, P)     SYSCALL(120, getresgid, P)
SYSCALL(121, getpgid, P)       SYSCALL(124, getsid, P)       SYSCALL(137, statfs, I)
SYSCALL(138, fstatfs, I)       SYSCALL(158, arch_prctl, P)   SYSCALL(162, sync, I)
SYSCALL(164, settimeofday, P)
SYSCALL(165, mount, I)         SYSCALL(166, umount2, I)      SYSCALL(169, reboot, P)
SYSCALL(170, sethostname, P)
SYSCALL(186, gettid, P)        SYSCALL(200, tkill, P)        SYSCALL(201, time, P)
SYSCALL(202, futex, P)         SYSCALL(204, sched_getaffinity, P)
SYSCALL(217, getdents64, I)    SYSCALL(218, set_tid_address, P)
SYSCALL(227, clock_settime, P) SYSCALL(228, clock_gettime, P)
SYSCALL(230, clock_nanosleep, P) SYSCALL(231, exit_group, P) SYSCALL(234, tgkill, P)
SYSCALL(257, openat, I)        SYSCALL(258, mkdirat, I)      SYSCALL(260, fchownat, I)
SYSCALL(262, newfstatat, I)
SYSCALL(263, unlinkat, I)      SYSCALL(264, renameat, I)     SYSCALL(265, linkat, I)
SYSCALL(266, symlinkat, I)     SYSCALL(267, readlinkat, I)   SYSCALL(268, fchmodat, I)
SYSCALL(269, faccessat, I)     SYSCALL(273, set_robust_list, P)
SYSCALL(280, utimensat, I)    SYSCALL(288, accept4, N)      SYSCALL(292, dup3, I)
SYSCALL(293, pipe2, I)         SYSCALL(302, prlimit64, P)    SYSCALL(318, getrandom, P)
/* kern36 extensions */
SYSCALL(1000, k36_procinfo, P) /* (int index, struct k36_procinfo *out): process list for ps; see <kernel/proc.h> */
SYSCALL(1001, k36_kinfo, I)    /* (int what, char *buf, size_t cap): text dumps (block devices, mounts, pci, memory map) */
SYSCALL(1010, k36_netinfo, N)  /* (int what, char *buf, size_t cap): network text dumps; <kernel/net_info.h> */
/* labs 5-6 (numbers 1100-1199 reserved for them; see <kernel/uapi_labs.h>) */
SYSCALL(1100, k36_vtop, L)     /* (int pid, uint64_t va, struct k36_vtop *out): reference page-table walk */
SYSCALL(1101, k36_ptdump, L)   /* (int pid|flags, struct k36_ptrange *out, long max): mapped ranges */
SYSCALL(1102, k36_labtest, L)  /* (int lab, int test, long arg): run a kernel-side lab test */
SYSCALL(1103, k36_vmstat, L)   /* (struct k36_vmstat *out): page-fault counters */
/* labs 1-4 (numbers 1200-1249 reserved for them; see labs/lab3, labs/lab4, user/include/k36_labs.h) */
SYSCALL(1200, k36_uptime_ms, L)  /* (void): milliseconds since boot; the worked example of lab 3 */
/* TODO(lab 3): the line for k36_getprocname, number 1201, goes here (handout, step 1) */
SYSCALL(1210, k36_schedtrace, L) /* (int op, struct k36_sched_seg *buf, long n): lab 4 trace */
SYSCALL(1220, k36_watch, P)      /* (int op, struct k36_watch_rec *buf, long max): grader's process watch; <kernel/uapi_labs.h> */
/* kernel tracing (numbers 1300-1349 reserved for it; kernel/trace/, user/include/k36_trace.h, docs/tracing.md) */
SYSCALL(1300, k36_trace_ctl, T)  /* (int op, void *arg, long val): start/stop/attach/status of a tracing session */
SYSCALL(1301, k36_trace_read, T) /* (struct k36_trace_event *buf, long max, long timeout_ms): drain trace events */
