/* pipe - run two programs connected by a pipe, exactly like the shell's  cmd1 | cmd2
 * ECE 3600 lab 2 (labs/lab2/handout.md). Your name: ____________________
 *
 *   pipe cmd1 cmd2       e.g.  pipe ls wc    does what  ls | wc  does
 *
 * cmd1 and cmd2 are single words (no arguments); they are found along $PATH. pipe waits
 * for both children and exits with cmd2's exit status (128+N if a signal N killed cmd2),
 * just as the shell's $? after a pipeline is the status of its last command. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define READ_END  0     /* pipe(fd) gives fd[0] for reading ... */
#define WRITE_END 1     /* ... and fd[1] for writing */

/* Runs in a CHILD process and never returns. Connect one end of the pipe to standard
 * input or output, close every pipe descriptor, and replace this program by cmd.
 *   which == WRITE_END: cmd's standard output (fd 1) goes into the pipe   (cmd1)
 *   which == READ_END:  cmd's standard input (fd 0) comes from the pipe   (cmd2) */
static void run_child(const char *cmd, int fd[2], int which) {
   /* TODO(lab 2), pseudo-code from the lecture:
    *   target = (which == WRITE_END) ? 1 : 0          (stdout or stdin)
    *   dup2(fd[which], target)                        (target now refers to the pipe)
    *   close(fd[READ_END]); close(fd[WRITE_END])      (always close BOTH pipe ends)
    *   execlp(cmd, cmd, (char *)NULL)                 (returns only on failure)
    *   print "pipe: CMD: <strerror(errno)>" on stderr and _exit(127) */
   (void)cmd; (void)fd; (void)which;
   _exit(127);
}

/* The exit status a shell would report for a child's wait status. */
static int shell_status(int status) {
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    if (WIFSIGNALED(status))
        return 128 + WTERMSIG(status);
    return 1;
}

int main(int argc, char **argv) {
   /* TODO(lab 2), pseudo-code from the lecture:
    *   if argc != 3: print "usage: pipe cmd1 cmd2" on stderr, return 1
    *   pipe(fd)                                   (check for -1: perror, return 1)
    *   pid1 = fork();  in the child: run_child(argv[1], fd, WRITE_END)
    *   pid2 = fork();  in the child: run_child(argv[2], fd, READ_END)
    *   close(fd[READ_END]); close(fd[WRITE_END])  (the parent needs neither end)
    *   waitpid(pid1, &status1, 0); waitpid(pid2, &status2, 0)
    *   return shell_status(status2) */
   (void)argc; (void)argv; (void)run_child; (void)shell_status;
   return 0;
}
