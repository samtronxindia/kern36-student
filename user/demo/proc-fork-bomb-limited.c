/* proc-fork-bomb-limited - how fast processes multiply when all fork
 *
 * What it shows: in each generation EVERY process forks once, so the number of processes
 * doubles: 1, 2, 4, 8, 16, 32 after 5 generations. A real fork bomb never stops and fills
 * the process table (kern36 allows 256 user processes; then fork fails with EAGAIN and the
 * system can hardly start anything else). This one is BOUNDED: at most 6 generations (64
 * processes), every process waits for its children and exits after a short pause, so the
 * table empties again within a second or two.
 * OSTEP chapter 5 (fork); "limited direct execution" and resource limits in chapter 6.
 *
 * Run it under:  procwatch /usr/demo/proc-fork-bomb-limited 4
 *                narrate -k fork,exit,wait /usr/demo/proc-fork-bomb-limited 3
 * What to point at: the tree doubling, generation by generation; that each fork returns
 * twice; the zombies being collected bottom-up.
 *
 *     proc-fork-bomb-limited [GENERATIONS]     1 to 6, default 4 */
#include "demo.h"

int main(int argc, char **argv) {
    int gens = argc > 1 ? atoi(argv[1]) : 4;
    if (gens < 1) gens = 1;
    if (gens > 6) { printf("(limited to 6 generations = 64 processes)\n"); gens = 6; }
    int gen = 0, children = 0;
    printf("generation 0: 1 process (pid %d)\n", (int)getpid());
    fflush(stdout);
    for (gen = 1; gen <= gens; gen++) {
        pid_t p = fork();
        if (p < 0) { printf("pid %d: fork failed: %s\n", (int)getpid(), strerror(errno)); break; }
        if (p > 0) { children++; continue; }
        children = 0;                     /* a new process: no children of its own yet */
        if (gen == gens) {
            printf("  generation %d: pid %d (parent %d), one of %d processes now\n", gen,
                   (int)getpid(), (int)getppid(), 1 << gen);
            fflush(stdout);
        }
    }
    demo_sleep(300);                      /* everybody exists at the same time for a moment */
    for (int i = 0; i < children; i++) wait(NULL);
    return 0;
}
