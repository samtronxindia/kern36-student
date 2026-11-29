/* forktest - fork() and wait() in action (OSTEP chapter 5).
 *   forktest [N]   creates N children (default 5); each prints its pid and exits with a
 *   different status; the parent waits for all of them and prints what it collected.
 * Also shows that the child gets a COPY of the parent's memory. */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/wait.h>

int main(int argc, char **argv) {
    int n = argc > 1 ? atoi(argv[1]) : 5;
    if (n < 1 || n > 1000) { fprintf(stderr, "usage: forktest [N (1-1000)]\n"); return 1; }
    int value = 100;
    printf("parent %d: forking %d children (value = %d)\n", getpid(), n, value);
    fflush(stdout);   /* otherwise the children would inherit (and print) buffered output */
    for (int i = 0; i < n; i++) {
        pid_t pid = fork();
        if (pid < 0) { perror("fork"); return 1; }
        if (pid == 0) {
            value += i;   /* changes the child's copy only */
            printf("  child %d: pid %d, parent %d, value = %d, exiting with %d\n", i, getpid(), getppid(), value, i % 256);
            return i % 256;
        }
    }
    int sum = 0, st;
    pid_t pid;
    while ((pid = wait(&st)) > 0) {
        if (WIFEXITED(st)) sum += WEXITSTATUS(st);
        else printf("  child %d was killed by signal %d\n", pid, WTERMSIG(st));
    }
    printf("parent %d: all children done, sum of exit statuses = %d, my value is still %d\n", getpid(), sum, value);
    return 0;
}
