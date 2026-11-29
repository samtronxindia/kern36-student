/* lab6test - run the lab 6 (locks and condition variables) tests inside kern36.
 *
 *   lab6test                 all core tests
 *   lab6test TEST...         counter basic many steal close        (the graded core tests)
 *                            nonblock eintr atomic                  (the graded stretch tests)
 *                            counter-time (the timing table), counter-timer, stress (extra)
 *   lab6test --pipebuf CMD [ARG...]
 *                            run CMD with YOUR buffer behind every pipe that CMD and its
 *                            children create (like booting with pipebuf=lab, but only for
 *                            CMD). Only once close, nonblock, eintr and atomic pass (it runs
 *                            them first if needed): a pipe without them can hang real programs.
 *
 * The tests run in the kernel (system call k36_labtest) as kernel threads calling your code
 * in kernel/labs/lab6_sync.c; the kernel prints the details (lines starting with "lab6:").
 * `lab6test counter-time` prints the numbers for the table at the end of lab6_sync.c. */
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include "../../kernel/include/kernel/uapi_labs.h"

static const struct { const char *name; int num; long arg; int core; } tests[] = {
    { "counter", LAB6_T_COUNTER, 0, 1 },     { "counter-timer", LAB6_T_COUNTER, 1, 0 },
    { "basic", LAB6_T_BB_BASIC, 0, 1 },      { "many", LAB6_T_BB_MANY, 0, 1 },
    { "steal", LAB6_T_BB_STEAL, 0, 1 },      { "close", LAB6_T_BB_CLOSE, 0, 1 },
    { "nonblock", LAB6_T_NONBLOCK, 0, 0 },   { "eintr", LAB6_T_EINTR, 0, 0 },
    { "atomic", LAB6_T_ATOMIC, 0, 0 },       { "counter-time", LAB6_T_COUNTER_TIME, 0, 0 },
    { "stress", LAB6_T_BB_STRESS, 0, 0 },
};
#define NTESTS (int)(sizeof tests / sizeof tests[0])

static void on_usr1(int sig) { (void)sig; }

/* The -EINTR test runs in a child (kernel threads never get signals). If the waits are not
 * interruptible the kernel test closes the buffer's other end after 1.5 s so that the call
 * returns anyway; the time-out here is only a last resort. */
static int eintr_one(long write) {
    pid_t p = fork();
    if (p == 0) {
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_handler = on_usr1;
        sigaction(SIGUSR1, &sa, NULL);
        long r = syscall(K36_SYS_LABTEST, 6, LAB6_T_EINTR, write);
        _exit(r == 0 ? 0 : 1);
    }
    for (int i = 0; i < 300; i++) {
        int st;
        if (waitpid(p, &st, WNOHANG) == p) return WIFEXITED(st) && WEXITSTATUS(st) == 0;
        usleep(10000);
    }
    printf("lab6test: a %s that had to wait, with a signal pending, did not return within 3 s.\n"
           "  hint: wait with cv_wait_intr() (it returns < 0 when a signal arrives) and return -EINTR;\n"
           "  cv_wait() cannot be interrupted.\n", write ? "lab6_bb_write" : "lab6_bb_read");
    kill(p, SIGKILL);
    return 0;
}

static int run(int i) {
    long r;
    if (tests[i].num == LAB6_T_EINTR) r = !(eintr_one(0) && eintr_one(1));
    else r = syscall(K36_SYS_LABTEST, 6, tests[i].num, tests[i].arg);
    if (r == -38) { printf("LAB6TEST %s ERROR (kernel without the lab system calls)\n", tests[i].name); return 1; }
    printf("LAB6TEST %s %s\n", tests[i].name, r == 0 ? "PASS" : "FAIL");
    fflush(stdout);
    return r != 0;
}

static int find(const char *name) {
    for (int i = 0; i < NTESTS; i++) if (!strcmp(tests[i].name, name)) return i;
    return -1;
}

/* lab6test --pipebuf CMD...: close and the stretch tests first (each only if it has not run
 * in this boot yet: the grader runs them just before), then exec CMD with the caller's pipes
 * on the student's buffer. Exit 3 if they did not all pass. */
static int pipebuf(char **cmd) {
    long ok = syscall(K36_SYS_LABTEST, 6, LAB6_T_STRETCH_OK, 0);
    if (ok < 0) { printf("lab6test --pipebuf: kernel without the lab system calls\n"); return 2; }
    long tried = ok >> 8;                /* run in this boot already, passed or not */
    if (!(tried & LAB6_OK_CLOSE)) run(find("close"));
    if (!(tried & LAB6_OK_NONBLOCK)) run(find("nonblock"));
    if (!(tried & LAB6_OK_EINTR_R)) run(find("eintr"));
    if (!(tried & LAB6_OK_ATOMIC)) run(find("atomic"));
    if (syscall(K36_SYS_LABTEST, 6, LAB6_T_PIPEBUF, 0) != 0) {
        printf("lab6test --pipebuf: not run: real pipes use your buffer only once lab6test close, nonblock, "
               "eintr and atomic pass (end of file and broken pipe, then stretch (a), (b), (c))\n");
        return 3;
    }
    fflush(stdout);
    execvp(cmd[0], cmd);
    perror(cmd[0]);
    return 127;
}

int main(int argc, char **argv) {
    int fails = 0;
    if (argc >= 2 && !strcmp(argv[1], "--pipebuf")) {
        if (argc < 3) { fprintf(stderr, "usage: lab6test --pipebuf CMD [ARG...]\n"); return 2; }
        return pipebuf(argv + 2);
    }
    if (argc == 1) {
        for (int i = 0; i < NTESTS; i++) if (tests[i].core) fails += run(i);
    } else {
        for (int a = 1; a < argc; a++) {
            int found = 0;
            for (int i = 0; i < NTESTS; i++)
                if (!strcmp(argv[a], tests[i].name)) { fails += run(i); found = 1; }
            if (!found) { fprintf(stderr, "lab6test: unknown test '%s'\n", argv[a]); return 2; }
        }
    }
    printf("LAB6TEST done: %d failed\n", fails);
    return fails ? 1 : 0;
}
