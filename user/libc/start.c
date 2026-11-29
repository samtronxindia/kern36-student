/* start.c - from the start-up stack to main(), and from main() back to the kernel. */
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>
#include <sys/auxv.h>
#include "internal.h"

int errno;
char **environ;
const char *__progname = "";
unsigned long __page_size = 4096;
void (*__stdio_exit_hook)(void);

int main(int argc, char **argv, char **envp);

#define AT_NULL 0
#define AT_PAGESZ 6
static unsigned long *__auxv;

/* The auxiliary vector the kernel passed (AT_UID, AT_EUID, AT_SECURE, ...); 0 if absent. */
unsigned long getauxval(unsigned long type) {
    if (!__auxv) return 0;
    for (unsigned long *a = __auxv; a[0] != AT_NULL; a += 2) if (a[0] == type) return a[1];
    errno = ENOENT;
    return 0;
}

long __sys_ret(long r) {
    if (r < 0 && r > -4096) {
        errno = (int)-r;
        return -1;
    }
    return r;
}

_Noreturn void __libc_start(long *sp) {
    int argc = (int)sp[0];
    char **argv = (char **)(sp + 1);
    char **envp = argv + argc + 1;
    environ = envp;
    char **p = envp;
    while (*p) p++;
    __auxv = (unsigned long *)(p + 1);
    for (unsigned long *aux = __auxv; aux[0] != AT_NULL; aux += 2)
        if (aux[0] == AT_PAGESZ && aux[1]) __page_size = aux[1];
    /* Secure mode (AT_SECURE: a set-user/group-ID program): the caller's environment must
     * not change how the C library behaves. */
    if (getauxval(AT_SECURE)) {
        for (char **e = environ; *e;) {
            if (!strncmp(*e, "MALLOC_CHECK=", 13) || !strncmp(*e, "TMPDIR=", 7)) {
                char **q = e;
                do q[0] = q[1]; while (*q++);
            } else {
                e++;
            }
        }
    }
    if (argc > 0 && argv[0]) {
        const char *s = argv[0];
        __progname = s;
        for (; *s; s++)
            if (*s == '/' && s[1]) __progname = s + 1;
    }
    exit(main(argc, argv, envp));
}

/* ---- exit and atexit ---------------------------------------------------------------- */
#define ATEXIT_MAX 32
static void (*atexit_fns[ATEXIT_MAX])(void);
static int atexit_count;

int atexit(void (*fn)(void)) {
    if (atexit_count >= ATEXIT_MAX) return -1;
    atexit_fns[atexit_count++] = fn;
    return 0;
}

_Noreturn void exit(int status) {
    while (atexit_count > 0) atexit_fns[--atexit_count]();
    if (__stdio_exit_hook) __stdio_exit_hook();
    _exit(status);
}

_Noreturn void _Exit(int status) { _exit(status); }

_Noreturn void _exit(int status) {
    for (;;) {
        __sc1(SYS_exit_group, status);
        __sc1(SYS_exit, status);
    }
}
