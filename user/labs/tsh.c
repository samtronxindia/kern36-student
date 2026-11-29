/* tsh - a tiny teaching shell. ECE 3600 lab 2, stretch part (labs/lab2/handout.md).
 *
 * Reads one line at a time (prompt "tsh> " when standard input is a terminal), splits it
 * into words at spaces and tabs (no quotes, no variables, no redirection), and runs it:
 *     exit [N]          leave the shell
 *     cd [DIR]          change directory (default: $HOME)
 *     cmd args...       fork, execvp in the child, waitpid in the parent
 * The status of the last command is remembered and returned by `exit` without N.
 *
 * STRETCH: make  cmd1 args | cmd2 args  work (two commands, then any number: N-stage).
 * The line is already split into commands at every "|" word (see split_pipeline); write
 * run_pipeline() below. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define MAX_LINE 1024
#define MAX_WORDS 64
#define MAX_CMDS 16

static int last_status = 0;     /* like $? */

/* Split line into words (modifies line). Returns the number of words; words[n] = NULL. */
static int split_words(char *line, char **words) {
    int n = 0;
    char *p = line;
    while (*p && n < MAX_WORDS - 1) {
        while (*p == ' ' || *p == '\t' || *p == '\n')
            *p++ = '\0';
        if (!*p)
            break;
        words[n++] = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '\n')
            p++;
    }
    words[n] = NULL;
    return n;
}

/* Cut the word list at every "|": cmds[i] points to the first word of command i, and the
 * "|" words are replaced by NULL so that every cmds[i] is a NULL-terminated argv.
 * Returns the number of commands, or -1 for an empty command (e.g. "ls |" or "| wc"). */
static int split_pipeline(char **words, int nwords, char ***cmds) {
    int n = 0;
    cmds[n++] = words;
    for (int i = 0; i < nwords; i++) {
        if (strcmp(words[i], "|") == 0) {
            if (n == MAX_CMDS)
                return -1;
            words[i] = NULL;
            cmds[n++] = &words[i + 1];
        }
    }
    for (int i = 0; i < n; i++)
        if (cmds[i][0] == NULL)
            return -1;
    return n;
}

/* The status a shell reports for a wait status. */
static int shell_status(int status) {
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    if (WIFSIGNALED(status))
        return 128 + WTERMSIG(status);
    return 1;
}

/* In a child: replace this process by argv[0]. Never returns. */
static void exec_command(char **argv) {
    execvp(argv[0], argv);
    fprintf(stderr, "tsh: %s: %s\n", argv[0], strerror(errno));
    _exit(127);
}

/* One command, no pipe. */
static int run_command(char **argv) {
    pid_t pid = fork();
    if (pid < 0) {
        perror("tsh: fork");
        return 1;
    }
    if (pid == 0)
        exec_command(argv);
    int status;
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR)
            return 1;
    return shell_status(status);
}

/* n >= 2 commands connected by pipes: cmds[0] | cmds[1] | ... | cmds[n-1].
 * Returns the status of the LAST command (like the shell). */
static int run_pipeline(char ***cmds, int n) {
   /* TODO(lab 2 stretch). Two commands first (like pipe.c), then any number:
    *   prev_read = -1
    *   for i = 0 .. n-1:
    *       if i < n-1: pipe(fd)                    (not after the last command)
    *       pids[i] = fork()
    *       child:  if prev_read != -1: dup2(prev_read, 0), close(prev_read)
    *               if i < n-1: dup2(fd[1], 1), close(fd[1]), close(fd[0])
    *               exec_command(cmds[i])
    *       parent: close(prev_read) if it is open; close(fd[1]) if there is a pipe;
    *               prev_read = fd[0]
    *   waitpid() for every pid; return shell_status() of the LAST one */
   (void)cmds; (void)n;
   fprintf(stderr, "tsh: pipes are not supported yet\n");
   return 1;
}

/* Builtins run inside the shell process itself (a child could not change OUR directory).
 * Returns 1 if argv was a builtin. */
static int builtin(char **argv) {
    if (strcmp(argv[0], "exit") == 0) {
        exit(argv[1] ? atoi(argv[1]) : last_status);
    }
    if (strcmp(argv[0], "cd") == 0) {
        const char *dir = argv[1] ? argv[1] : getenv("HOME");
        if (!dir || chdir(dir) < 0) {
            fprintf(stderr, "tsh: cd: %s: %s\n", dir ? dir : "", strerror(errno));
            last_status = 1;
        } else {
            last_status = 0;
        }
        return 1;
    }
    return 0;
}

int main(void) {
    char line[MAX_LINE];
    char *words[MAX_WORDS];
    char **cmds[MAX_CMDS];
    int interactive = isatty(0);
    for (;;) {
        if (interactive) {
            printf("tsh> ");
            fflush(stdout);
        }
        if (!fgets(line, sizeof line, stdin))
            break;                          /* end of input (Ctrl+D) */
        int nwords = split_words(line, words);
        if (nwords == 0)
            continue;
        int n = split_pipeline(words, nwords, cmds);
        if (n < 0) {
            fprintf(stderr, "tsh: syntax error near |\n");
            last_status = 2;
        } else if (n == 1) {
            if (!builtin(cmds[0]))
                last_status = run_command(cmds[0]);
        } else {
            last_status = run_pipeline(cmds, n);
        }
        fflush(stdout);
    }
    return last_status;
}
