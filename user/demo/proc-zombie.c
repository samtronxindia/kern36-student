/* proc-zombie - an exited child nobody waited for is a zombie
 *
 * What it shows: the child exits at once, but the parent sleeps 3 seconds before it calls
 * wait(). Meanwhile the child is a ZOMBIE: it runs no more and has no memory, but the
 * kernel keeps its process table entry (pid, exit status, CPU time) for the parent. `ps`
 * (run by the demo after 1 s) shows it with state Z. wait() reads the status and the entry
 * is freed. OSTEP chapter 5 (wait); the "zombie" state of chapter 4's process states.
 *
 * Run it under:  procwatch /usr/demo/proc-zombie     (the tree shows Z for 3 s)
 *                narrate -k proc /usr/demo/proc-zombie
 * What to point at: the Z line in ps; "it was a zombie for 3000 ms" in the wait line.
 *
 *     proc-zombie [SECONDS]        how long the parent waits before wait() (default 3) */
#include "demo.h"

int main(int argc, char **argv) {
    int secs = argc > 1 ? atoi(argv[1]) : 3;
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) { perror("fork"); return 1; }
    if (pid == 0) {
        printf("child %d: exiting now\n", (int)getpid());
        return 3;
    }
    printf("parent %d: not calling wait() for %d s; the child %d is a zombie meanwhile\n", (int)getpid(),
           secs, (int)pid);
    demo_sleep(1000);
    printf("parent: ps shows the zombie (state Z):\n");
    fflush(stdout);
    pid_t ps = fork();
    if (ps == 0) { execl("/bin/ps", "ps", (char *)NULL); _exit(127); }
    waitpid(ps, NULL, 0);
    if (secs > 1) demo_sleep((secs - 1) * 1000L);
    int st;
    pid_t w = waitpid(pid, &st, 0);
    printf("parent: wait collected %d (exit status %d); the zombie is gone\n", (int)w,
           WIFEXITED(st) ? WEXITSTATUS(st) : -1);
    return 0;
}
