/* time - run a command and report how long it took.   time [-p] [-v] COMMAND [ARG...]
 * Prints to standard error, after the command finishes:
 *   real  wall-clock time from fork to the end of wait4 (CLOCK_MONOTONIC)
 *   user  CPU time the command (and the children it waited for) spent in user mode
 *   sys   CPU time it spent in the kernel, in system calls and page faults
 * user and sys come from the struct rusage that wait4(2) fills in. On kern36 the kernel
 * measures them by sampling: at every timer tick (1 ms) it charges the tick to the running
 * process, as user or system time depending on where the interrupt found it
 * (kernel/proc/acct.c), so very short commands show 0.000. A command that waits (sleep,
 * reading the keyboard) uses real time but no CPU time.
 * -p prints the POSIX format ("real 1.23"); -v also prints the exit status.
 * Exit status: that of COMMAND; 127 if it was not found, 126 if it could not be run,
 * 128+N if signal N killed it. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <sys/resource.h>
#include <sys/wait.h>

/* Integer arithmetic only, so it also works when built with USER_FPU=0. */
static long long now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static void show(const char *label, long long us, int posix) {
    if (posix) {
        long long cs = (us + 5000) / 10000;               /* hundredths, rounded */
        fprintf(stderr, "%s %lld.%02lld\n", label, cs / 100, cs % 100);
    } else {
        long long ms = (us + 500) / 1000;
        fprintf(stderr, "%-4s    %lldm%lld.%03llds\n", label, ms / 60000, ms / 1000 % 60, ms % 1000);
    }
}
static long long tv_us(const struct timeval *tv) { return (long long)tv->tv_sec * 1000000 + tv->tv_usec; }

int main(int argc, char **argv) {
    int posix = 0, verbose = 0, i = 1;
    for (; i < argc && argv[i][0] == '-'; i++) {
        if (!strcmp(argv[i], "-p")) posix = 1;
        else if (!strcmp(argv[i], "-v")) verbose = 1;
        else if (!strcmp(argv[i], "--")) { i++; break; }
        else if (!strcmp(argv[i], "--help")) { printf("usage: time [-p] [-v] COMMAND [ARG...]\n"); return 0; }
        else { fprintf(stderr, "time: unknown option %s\nusage: time [-p] [-v] COMMAND [ARG...]\n", argv[i]); return 2; }
    }
    if (i >= argc) { fprintf(stderr, "usage: time [-p] [-v] COMMAND [ARG...]\n"); return 2; }
    long long t0 = now_us();
    pid_t pid = fork();
    if (pid < 0) { perror("time: fork"); return 126; }
    if (pid == 0) {
        execvp(argv[i], argv + i);
        int e = errno;
        fprintf(stderr, "time: %s: %s\n", argv[i], strerror(e));
        _exit(e == ENOENT ? 127 : 126);
    }
    /* Like the shell for a foreground job: Ctrl+C is for the command, not for us. */
    signal(SIGINT, SIG_IGN);
    signal(SIGQUIT, SIG_IGN);
    int st = 0;
    struct rusage ru;
    memset(&ru, 0, sizeof ru);
    while (wait4(pid, &st, 0, &ru) < 0) {
        if (errno != EINTR) { perror("time: wait4"); return 126; }
    }
    long long real = now_us() - t0;
    int code;
    if (WIFSIGNALED(st)) {
        fprintf(stderr, "Command terminated by signal %d (%s)\n", WTERMSIG(st), strsignal(WTERMSIG(st)));
        code = 128 + WTERMSIG(st);
    } else {
        code = WEXITSTATUS(st);
        if (verbose) fprintf(stderr, "Command exited with status %d\n", code);
    }
    show("real", real, posix);
    show("user", tv_us(&ru.ru_utime), posix);
    show("sys", tv_us(&ru.ru_stime), posix);
    return code;
}
