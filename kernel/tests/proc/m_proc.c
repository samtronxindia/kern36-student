#ifndef KFS_KERNEL /* user-space test: empty in the kernel build (see wrap.sh) */
/* musl static process test: fork/execve/waitpid, signals through musl's sigaction (its own
 * sa_restorer), raise, sigprocmask, kill, nanosleep, process groups, getrlimit. */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t got;
static void handler(int s, siginfo_t *si, void *uc) { (void)uc; got = s + (si->si_pid == getpid() ? 100 : 0); }

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "m_proc: check failed line %d: %s\n", __LINE__, #c); bad++; } } while (0)

extern char **environ;

int main(void) {
    int bad = 0, st;
    pid_t pid = fork();
    if (pid == 0) {
        char *av[] = { "t_exec", "noop", NULL };
        execve("/ptest/t_exec", av, environ);
        _exit(127);
    }
    CHECK(pid > 0);
    CHECK(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    pid = fork();
    if (pid == 0) _exit(33);
    CHECK(waitpid(pid, &st, 0) == pid && WEXITSTATUS(st) == 33);
    CHECK(waitpid(-1, &st, WNOHANG) == -1 && errno == ECHILD);

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = handler;
    sa.sa_flags = SA_SIGINFO;
    CHECK(sigaction(SIGUSR1, &sa, NULL) == 0);
    raise(SIGUSR1);
    CHECK(got == SIGUSR1 + 100);
    sigset_t set, old;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR2);
    CHECK(sigaction(SIGUSR2, &sa, NULL) == 0);
    got = 0;
    CHECK(sigprocmask(SIG_BLOCK, &set, &old) == 0);
    kill(getpid(), SIGUSR2);
    CHECK(got == 0);
    CHECK(sigprocmask(SIG_SETMASK, &old, NULL) == 0);
    CHECK(got == SIGUSR2 + 100);

    pid = fork();
    if (pid == 0) { pause(); _exit(0); }
    struct timespec ts = { 0, 20 * 1000 * 1000 };
    nanosleep(&ts, NULL);
    CHECK(kill(pid, SIGTERM) == 0);
    CHECK(waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM);

    pid = fork();
    if (pid == 0) { setpgid(0, 0); _exit(getpgrp() == getpid() ? 0 : 1); }
    CHECK(waitpid(pid, &st, 0) == pid && st == 0);
    struct rlimit rl;
    CHECK(getrlimit(RLIMIT_STACK, &rl) == 0 && rl.rlim_cur == 8u << 20);
    CHECK(getppid() == 1);
    printf("m_proc: %s\n", bad ? "FAILED" : "ok");
    return bad ? 1 : 0;
}
#endif
