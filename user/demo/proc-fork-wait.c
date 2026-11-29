/* proc-fork-wait - fork makes a copy, wait collects it
 *
 * What it shows: the parent calls fork(); now there are two processes running the same
 * program, told apart only by fork's return value (0 in the child, the child's pid in the
 * parent). The child changes a variable (its own copy: the parent's stays the same), works
 * a little and exits with status 7; the parent blocks in wait() until then, and gets the
 * status. OSTEP chapter 5 (5.1 fork, 5.2 wait).
 *
 * Run it under:  narrate /usr/demo/proc-fork-wait   (add -S to step through it)
 *                procwatch /usr/demo/proc-fork-wait
 * What to point at: "calls fork: new child", the parent "is blocked: waiting for its child
 * N to exit", the child's exit (a zombie until...), "collects its child ... with wait". */
#include "demo.h"

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    int x = 100;
    printf("parent: pid %d, x = %d; calling fork()\n", (int)getpid(), x);
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) { perror("fork"); return 1; }
    if (pid == 0) {
        x = 200;
        printf("child:  pid %d, parent %d, fork returned 0; I set x = %d\n", (int)getpid(), (int)getppid(), x);
        demo_burn(20);
        printf("child:  exiting with status 7\n");
        return 7;
    }
    printf("parent: fork returned %d (the child's pid); waiting for it\n", (int)pid);
    int st;
    pid_t w = wait(&st);
    printf("parent: wait returned %d, the child exited with %d; my x is still %d\n", (int)w,
           WIFEXITED(st) ? WEXITSTATUS(st) : -1, x);
    return 0;
}
