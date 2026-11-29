/* pipetest - a pipe between two processes, built by hand (what the shell does for a | b).
 *   pipetest            the child writes numbered lines into the pipe, the parent reads
 *   pipetest CMD1 CMD2  runs "CMD1 | CMD2" with pipe/fork/dup2/execvp, e.g. pipetest ls wc */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

int main(int argc, char **argv) {
    int fds[2];
    if (pipe(fds) < 0) { perror("pipe"); return 1; }
    if (argc == 3) {
       /* In the student tree this form simply asks the shell: writing it by hand with
        * pipe/fork/dup2/exec is lab 2 (user/labs/pipe.c). */
       char cmd[512];
       close(fds[0]); close(fds[1]);
       snprintf(cmd, sizeof cmd, "%s | %s", argv[1], argv[2]);
       execl("/bin/sh", "sh", "-c", cmd, (char *)0);
       perror("sh");
       return 127;
    }
    pid_t pid = fork();
    if (pid < 0) { perror("fork"); return 1; }
    if (pid == 0) {
        close(fds[0]);
        for (int i = 1; i <= 5; i++) {
            char line[64];
            int n = snprintf(line, sizeof line, "message %d from child %d\n", i, getpid());
            if (write(fds[1], line, (size_t)n) != n) { perror("write"); _exit(1); }
        }
        close(fds[1]);
        _exit(0);
    }
    close(fds[1]);
    char buf[256];
    ssize_t n;
    long total = 0;
    while ((n = read(fds[0], buf, sizeof buf)) > 0) {
        printf("parent read %zd bytes: %.*s", n, (int)n, buf);
        total += n;
    }
    close(fds[0]);
    waitpid(pid, 0, 0);
    printf("parent: end of file after %ld bytes\n", total);
    return 0;
}
