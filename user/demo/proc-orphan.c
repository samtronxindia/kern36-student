/* proc-orphan - a parent exits first: init adopts the children
 *
 * What it shows: the parent forks a child and exits at once. The child is now an ORPHAN:
 * the kernel makes init (pid 1) its new parent, so getppid() changes from the old parent's
 * pid to 1, and when the child exits init collects it with wait (no zombie stays behind).
 * The shell prompt comes back as soon as the parent exits; the child prints later.
 * OSTEP chapter 5 (process API); docs/process.md "Orphans".
 *
 * Run it under:  narrate -k proc /usr/demo/proc-orphan
 *                procwatch /usr/demo/proc-orphan     (the child moves under "1 init")
 * What to point at: "is an orphan: its parent ... exited; init (pid 1) adopts it", the
 * child's two getppid() lines, and at the end init's wait. */
#include "demo.h"

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) { perror("fork"); return 1; }
    if (pid == 0) {
        printf("child %d: my parent is %d\n", (int)getpid(), (int)getppid());
        fflush(stdout);
        demo_sleep(500);
        printf("child %d: my parent exited; now my parent is %d (init)\n", (int)getpid(), (int)getppid());
        demo_sleep(200);
        return 0;
    }
    demo_sleep(100);
    printf("parent %d: exiting without waiting for my child %d\n", (int)getpid(), (int)pid);
    return 0;
}
