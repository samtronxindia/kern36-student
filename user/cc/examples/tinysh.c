/* tinysh.c - a tiny shell: read a line, split it into words, run the command.
 * Supports the builtins cd and exit, and one "cmd1 | cmd2" pipeline.
 *     cc tinysh.c -o tinysh && ./tinysh */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

#define MAXARGS 32

static int split(char *line, char **argv) {
    int n = 0;
    for (char *t = strtok(line, " \t\n"); t && n < MAXARGS - 1; t = strtok(NULL, " \t\n")) argv[n++] = t;
    argv[n] = NULL;
    return n;
}

static void run(char **argv, int in, int out) {
    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        return;
    }
    if (pid == 0) {
        if (in != 0) { dup2(in, 0); close(in); }
        if (out != 1) { dup2(out, 1); close(out); }
        execvp(argv[0], argv);
        fprintf(stderr, "tinysh: %s: command not found\n", argv[0]);
        _exit(127);
    }
}

int main(void) {
    char line[256];
    for (;;) {
        printf("tinysh> ");
        fflush(stdout);
        if (!fgets(line, sizeof line, stdin)) break;
        char *bar = strchr(line, '|');
        char *left[MAXARGS], *right[MAXARGS];
        if (bar) *bar = 0;
        if (split(line, left) == 0) continue;
        if (!strcmp(left[0], "exit")) break;
        if (!strcmp(left[0], "cd")) {
            if (chdir(left[1] ? left[1] : "/") < 0) perror("cd");
            continue;
        }
        if (bar && split(bar + 1, right) > 0) {
            int fd[2];
            if (pipe(fd) < 0) {
                perror("pipe");
                continue;
            }
            run(left, 0, fd[1]);
            close(fd[1]);
            run(right, fd[0], 1);
            close(fd[0]);
            while (wait(NULL) > 0) ;
        } else {
            run(left, 0, 1);
            int status;
            wait(&status);
            if (WIFEXITED(status) && WEXITSTATUS(status)) printf("[exit %d]\n", WEXITSTATUS(status));
        }
    }
    printf("\n");
    return 0;
}
