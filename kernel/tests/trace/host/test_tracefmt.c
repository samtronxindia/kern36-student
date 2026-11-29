/* Unit test of user/lib/tracefmt.c (the strace/ktrace decoder) on the build host. */
#include <stdio.h>
#include <string.h>
#include "../../../../user/lib/tracefmt.h"

static int fails, checks;

static void check(const char *what, const char *got, const char *want) {
    checks++;
    if (strcmp(got, want)) {
        fails++;
        printf("FAIL %s\n  got:  %s\n  want: %s\n", what, got, want);
    }
}

static struct k36_trace_event enter(int nr, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                                    uint64_t a4, uint64_t a5) {
    struct k36_trace_event e;
    memset(&e, 0, sizeof e);
    e.kind = K36TR_EV_SYSCALL_ENTER;
    e.u.sys.nr = nr;
    uint64_t a[6] = { a0, a1, a2, a3, a4, a5 };
    memcpy(e.u.sys.args, a, sizeof a);
    return e;
}

static void data(struct k36_trace_event *e, int arg, const char *s, int len, int trunc) {
    e->flags |= K36TR_F_DATA | (trunc ? K36TR_F_TRUNC : 0);
    e->u.sys.data_arg = (uint8_t)arg;
    e->u.sys.data_len = (uint8_t)len;
    memcpy(e->u.sys.data, s, (size_t)len);
}

int main(void) {
    char b[512];
    struct k36_trace_event e, x;

    /* names come from syscall_list.h */
    check("name 1", tf_syscall_name(1), "write");
    check("name 59", tf_syscall_name(59), "execve");
    check("name 1300", tf_syscall_name(1300), "k36_trace_ctl");
    checks++; if (tf_syscall_name(999) != NULL) { fails++; printf("FAIL unknown name\n"); }
    checks++; if (tf_syscall_number("openat") != 257) { fails++; printf("FAIL number openat\n"); }
    checks++; if (tf_syscall_count() < 100) { fails++; printf("FAIL count\n"); }

    e = enter(1, 1, 0x1000, 3, 0, 0, 0);
    data(&e, 1, "hi\n", 3, 0);
    tf_format_call(b, sizeof b, &e, NULL);
    check("write", b, "write(1, \"hi\\n\", 3)");

    e = enter(257, (uint64_t)-100, 0x2000, 0101 | 01000 | 02000000, 0644, 0, 0);
    data(&e, 1, "/tmp/out", 8, 0);
    tf_format_call(b, sizeof b, &e, NULL);
    check("openat", b, "openat(AT_FDCWD, \"/tmp/out\", O_WRONLY|O_CREAT|O_TRUNC|O_CLOEXEC, 0644)");

    e = enter(2, 0x2000, 0, 0, 0, 0, 0);
    data(&e, 0, "/nonexistent", 12, 0);
    tf_format_call(b, sizeof b, &e, NULL);
    check("open without O_CREAT drops mode", b, "open(\"/nonexistent\", O_RDONLY)");
    tf_format_ret(b, sizeof b, 2, -2);
    check("ENOENT", b, "-1 ENOENT (No such file or directory)");
    tf_format_ret(b, sizeof b, 1, 3);
    check("ret 3", b, "3");

    e = enter(9, 0, 8192, 3, 0x22, (uint64_t)-1, 0);
    tf_format_call(b, sizeof b, &e, NULL);
    check("mmap", b, "mmap(NULL, 0x2000, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0)");
    tf_format_ret(b, sizeof b, 9, 0x7f0000001000LL);
    check("mmap ret", b, "0x7f0000001000");
    tf_format_ret(b, sizeof b, 9, -12);
    check("mmap ENOMEM", b, "-1 ENOMEM (Cannot allocate memory)");

    e = enter(62, 42, 15, 0, 0, 0, 0);
    tf_format_call(b, sizeof b, &e, NULL);
    check("kill", b, "kill(42, SIGTERM)");

    /* read: the buffer comes from the exit event, only when the call succeeded */
    e = enter(0, 0, 0x3000, 128, 0, 0, 0);
    memset(&x, 0, sizeof x);
    x.kind = K36TR_EV_SYSCALL_EXIT;
    x.u.ret.nr = 0;
    x.u.ret.ret = 5;
    data(&x, 1, "ab\tc\001", 5, 0);
    tf_format_call(b, sizeof b, &e, &x);
    check("read", b, "read(0, \"ab\\tc\\x01\", 128)");
    tf_format_call(b, sizeof b, &e, NULL);
    check("read without exit", b, "read(0, 0x3000, 128)");

    /* a long string is truncated with ... */
    e = enter(59, 0x4000, 0x5000, 0x6000, 0, 0, 0);
    data(&e, 0, "/usr/share/doc/a-very-long-name-x", 32, 1);
    tf_format_call(b, sizeof b, &e, NULL);
    check("execve trunc", b, "execve(\"/usr/share/doc/a-very-long-name-\"..., 0x5000, 0x6000)");

    /* unknown number: syscall_NNN with all six registers */
    e = enter(1299, 1, 2, 3, 0, 0, 0);
    tf_format_call(b, sizeof b, &e, NULL);
    check("unknown", b, "syscall_1299(0x1, 0x2, 0x3, 0, 0, 0)");
    tf_format_ret(b, sizeof b, 1299, -38);
    check("ENOSYS", b, "-1 ENOSYS (Function not implemented)");

    /* a bad pointer: the kernel could not copy the string */
    e = enter(4, 0x10, 0x7000, 0, 0, 0, 0);
    e.flags = K36TR_F_FAULT;
    tf_format_call(b, sizeof b, &e, NULL);
    check("stat bad ptr", b, "stat(0x10, 0x7000)");

    e = enter(61, (uint64_t)-1, 0x8000, 1, 0, 0, 0);
    tf_format_call(b, sizeof b, &e, NULL);
    check("wait4", b, "wait4(-1, 0x8000, WNOHANG, NULL)");

    e = enter(263, (uint64_t)-100, 0x9000, 0x200, 0, 0, 0);
    data(&e, 1, "d", 1, 0);
    tf_format_call(b, sizeof b, &e, NULL);
    check("unlinkat", b, "unlinkat(AT_FDCWD, \"d\", AT_REMOVEDIR)");

    e = enter(16, 1, 0x5413, 0xa000, 0, 0, 0);
    tf_format_call(b, sizeof b, &e, NULL);
    check("ioctl", b, "ioctl(1, TIOCGWINSZ, 0xa000)");

    e = enter(95, 022, 0, 0, 0, 0, 0);
    tf_format_call(b, sizeof b, &e, NULL);
    check("umask", b, "umask(022)");
    tf_format_ret(b, sizeof b, 95, 022);
    check("umask ret", b, "022");

    tf_open_flags(b, sizeof b, 02 | 0100 | 0x40000000);
    check("open flags leftover", b, "O_RDWR|O_CREAT|0x40000000");
    tf_mmap_prot(b, sizeof b, 0);
    check("PROT_NONE", b, "PROT_NONE");

    tf_pf_error(b, sizeof b, 6, 0);
    check("pf write not present", b, "write, not present");
    tf_pf_error(b, sizeof b, 0x15, 1);
    check("pf exec protection user", b, "exec, protection, user");
    tf_pf_error(b, sizeof b, 0, 1);
    check("pf kernel read", b, "read, not present, kernel");

    check("vec timer", tf_vector_name(K36TR_TIMER_VECTOR), "timer");
    check("vec kbd", tf_vector_name(0x31), "keyboard");
    check("vec pf", tf_vector_name(14), "page fault");
    check("mnemonic", tf_exception_mnemonic(13), "#GP");

    tf_wait_status(b, sizeof b, 3 << 8);
    check("exit 3", b, "exited with 3");
    tf_wait_status(b, sizeof b, 11 | 0x80);
    check("segv", b, "killed by SIGSEGV (core dumped)");

    /* a tiny buffer never overflows and stays NUL-terminated */
    char small[8];
    size_t n = tf_format_ret(small, sizeof small, 2, -2);
    checks++; if (n != 7 || strcmp(small, "-1 ENOE")) { fails++; printf("FAIL small buffer: %zu %s\n", n, small); }

    tf_format_bytes(b, sizeof b, "q\"\\", 3, 0);
    check("escapes", b, "\"q\\\"\\\\\"");

    printf("tracefmt host test: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
