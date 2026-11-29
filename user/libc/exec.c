/* exec.c - the exec family built on execve, PATH search, and system(). */
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <stdarg.h>
#include <signal.h>
#include <limits.h>
#include <sys/wait.h>
#include "internal.h"

int execv(const char *path, char *const argv[]) { return execve(path, argv, environ); }

/* Run a file that has no #! line and is not ELF as a shell script, like POSIX execvp. */
static void exec_as_script(const char *path, char *const argv[], char *const envp[]) {
    int n = 0;
    while (argv[n]) n++;
    char **nargv = malloc((size_t)(n + 2) * sizeof *nargv);
    if (!nargv) return;
    nargv[0] = "sh";
    nargv[1] = (char *)path;
    for (int i = 1; i <= n; i++) nargv[i + 1] = argv[i];
    execve("/bin/sh", nargv, envp);
    free(nargv);
}

int execvpe(const char *file, char *const argv[], char *const envp[]) {
    if (!*file) { errno = ENOENT; return -1; }
    if (strchr(file, '/')) {
        execve(file, argv, envp);
        if (errno == ENOEXEC) exec_as_script(file, argv, envp);
        return -1;
    }
    const char *path = getenv("PATH");
    if (!path) path = "/bin:/usr/bin:/sbin";
    size_t fl = strlen(file);
    if (fl > NAME_MAX) { errno = ENAMETOOLONG; return -1; }
    char buf[PATH_MAX];
    int saw_eacces = 0;
    for (const char *p = path;; ) {
        const char *e = strchrnul(p, ':');
        size_t dl = (size_t)(e - p);
        if (dl + fl + 2 <= sizeof buf) {
            if (dl) { memcpy(buf, p, dl); buf[dl] = '/'; dl++; } /* empty entry = "." */
            memcpy(buf + dl, file, fl + 1);
            execve(buf, argv, envp);
            if (errno == ENOEXEC) { exec_as_script(buf, argv, envp); return -1; }
            if (errno == EACCES) saw_eacces = 1;
            else if (errno != ENOENT && errno != ENOTDIR) return -1;
        }
        if (!*e) break;
        p = e + 1;
    }
    errno = saw_eacces ? EACCES : ENOENT;
    return -1;
}

int execvp(const char *file, char *const argv[]) { return execvpe(file, argv, environ); }

/* Collect a NULL-terminated variable argument list into an argv array on the stack. */
#define COLLECT(arg, ap, argv)                                                    \
    int n_ = 1;                                                                   \
    va_list c_;                                                                   \
    va_copy(c_, ap);                                                              \
    while (va_arg(c_, char *)) n_++;                                              \
    va_end(c_);                                                                   \
    if (n_ > 1024) { errno = E2BIG; return -1; }                                  \
    char *argv[n_ + 1];                                                           \
    argv[0] = (char *)(arg);                                                      \
    for (int i_ = 1; i_ <= n_; i_++) argv[i_] = va_arg(ap, char *);

int execl(const char *path, const char *arg, ...) {
    va_list ap;
    va_start(ap, arg);
    COLLECT(arg, ap, argv);
    va_end(ap);
    return execve(path, argv, environ);
}

int execlp(const char *file, const char *arg, ...) {
    va_list ap;
    va_start(ap, arg);
    COLLECT(arg, ap, argv);
    va_end(ap);
    return execvp(file, argv);
}

int execle(const char *path, const char *arg, ...) {
    va_list ap;
    va_start(ap, arg);
    COLLECT(arg, ap, argv);
    char **envp = va_arg(ap, char **);
    va_end(ap);
    return execve(path, argv, envp);
}

/* system(): /bin/sh -c cmd, with SIGINT and SIGQUIT ignored and SIGCHLD blocked in the
 * caller while the command runs (POSIX). */
int system(const char *cmd) {
    if (!cmd) return access("/bin/sh", X_OK) == 0;
    struct sigaction ign, old_int, old_quit;
    sigset_t block, old_mask;
    ign.sa_handler = SIG_IGN;
    ign.sa_flags = 0;
    sigemptyset(&ign.sa_mask);
    sigaction(SIGINT, &ign, &old_int);
    sigaction(SIGQUIT, &ign, &old_quit);
    sigemptyset(&block);
    sigaddset(&block, SIGCHLD);
    sigprocmask(SIG_BLOCK, &block, &old_mask);
    int status = -1;
    pid_t pid = fork();
    if (pid == 0) {
        sigaction(SIGINT, &old_int, 0);
        sigaction(SIGQUIT, &old_quit, 0);
        sigprocmask(SIG_SETMASK, &old_mask, 0);
        execl("/bin/sh", "sh", "-c", cmd, (char *)0);
        _exit(127);
    }
    if (pid > 0) {
        while (waitpid(pid, &status, 0) < 0)
            if (errno != EINTR) { status = -1; break; }
    }
    sigaction(SIGINT, &old_int, 0);
    sigaction(SIGQUIT, &old_quit, 0);
    sigprocmask(SIG_SETMASK, &old_mask, 0);
    return status;
}
