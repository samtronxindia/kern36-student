/* pipe.c - processes: fork, pipe, exec and wait.
 * The parent sends lines through a pipe to a child that runs "wc -l"; a second child
 * computes something and reports through its exit status.
 *     cc pipe.c -o pipe && ./pipe */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

int main(void) {
    int fd[2];
    if (pipe(fd) < 0) {
        perror("pipe");
        return 1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        return 1;
    }
    if (pid == 0) {
        /* child: read the pipe on standard input and count the lines */
        dup2(fd[0], 0);
        close(fd[0]);
        close(fd[1]);
        execlp("wc", "wc", "-l", (char *)NULL);
        perror("exec wc");
        _exit(127);
    }
    close(fd[0]);
    char line[64];
    for (int i = 1; i <= 5; i++) {
        int n = snprintf(line, sizeof line, "line %d from process %d\n", i, (int)getpid());
        write(fd[1], line, n);
    }
    close(fd[1]);   /* end of file for the child */
    int status;
    waitpid(pid, &status, 0);
    printf("wc exited with status %d\n", WEXITSTATUS(status));

    pid_t worker = fork();
    if (worker == 0) {
        int sum = 0;
        for (int i = 1; i <= 10; i++) sum += i;
        _exit(sum);     /* 55 */
    }
    waitpid(worker, &status, 0);
    printf("worker %d computed %d\n", (int)worker, WEXITSTATUS(status));
    return 0;
}
