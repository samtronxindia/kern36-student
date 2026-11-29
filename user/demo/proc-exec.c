/* proc-exec - exec replaces the program, not the process
 *
 * What it shows: the process prints its pid, then calls execv("/bin/sh", ...) with a
 * command that prints the shell's $$ (its pid): the SAME pid, but a different program
 * (the name in ps changes from proc-exec to sh). Nothing after a successful exec runs:
 * the old program is gone. Then the usual fork + exec + wait pattern of a shell, with
 * /bin/echo. OSTEP chapter 5 (5.3 exec, 5.4 "why? motivating the API").
 *
 * Run it under:  narrate -k proc /usr/demo/proc-exec
 * What to point at: "calls exec: it now runs /bin/sh (same pid, new program)"; the pid the
 * shell prints; the echo child's fork, exec and wait. */
#include "demo.h"

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "--exec-self")) {
        printf("proc-exec: I am pid %d, now calling execv(\"/bin/sh\", ...)\n", (int)getpid());
        fflush(stdout);
        execl("/bin/sh", "sh", "-c", "echo \"sh: I am pid $$: the same process, a new program\"", (char *)NULL);
        perror("execl");                 /* only reached if exec failed */
        return 1;
    }
    printf("proc-exec: pid %d. First fork + exec + wait, as a shell runs a command:\n", (int)getpid());
    fflush(stdout);
    pid_t c = fork();
    if (c == 0) {
        execl("/bin/echo", "echo", "  echo: hello from /bin/echo, a new program in the child", (char *)NULL);
        _exit(127);
    }
    waitpid(c, NULL, 0);
    printf("proc-exec: now exec without fork: this process becomes the shell\n");
    fflush(stdout);
    execl(argv[0], argv[0], "--exec-self", (char *)NULL);
    perror("exec");
    return 1;
}
