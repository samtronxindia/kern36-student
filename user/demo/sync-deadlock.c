/* sync-deadlock - two processes wait for each other (undone at 3 s)
 *
 *   sync-deadlock            deadlock: A waits for B's message, B waits for A's
 *   sync-deadlock -f         fixed: A sends first, so nobody waits forever
 *
 * What it shows: OSTEP chapter 32 (common concurrency problems: deadlock). Two pipes
 * connect A and B. A first reads from pipe 1 and only then writes to pipe 2; B first reads
 * pipe 2 and only then writes pipe 1. Each holds "the thing the other needs" (its own
 * message, not yet sent) and waits for the other's: a cycle, so no one can ever go on.
 * It is safe: the parent gives them 3 seconds, then ends them and reports what happened. A real deadlock would need a reboot or a kill.
 *
 * Run it under:   lockwatch /usr/demo/sync-deadlock       then   lockwatch /usr/demo/sync-deadlock -f
 * Point at: two "BLOCKS reading pipe N" lines and then NOTHING: no wake-up, no broadcast
 * (the quiet is the symptom). In the -f run the first block is followed by a wake-up. */
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/wait.h>

static void party(const char *me, const char *other, int rd, int wr, int first) {
    char buf[16];
    if (first) {
        printf("%s (pid %d): sending my message first\n", me, (int)getpid());
        if (write(wr, "hello", 5) != 5) _exit(1);
    }
    printf("%s (pid %d): waiting for a message from %s\n", me, (int)getpid(), other);
    if (read(rd, buf, sizeof buf) <= 0) _exit(1);
    printf("%s: got the message from %s\n", me, other);
    if (!first && write(wr, "hello", 5) != 5) _exit(1);
    _exit(0);
}

int main(int argc, char **argv) {
    int fixed = argc > 1 && !strcmp(argv[1], "-f");
    int p1[2], p2[2];                    /* p1: B -> A, p2: A -> B */
    if (pipe(p1) < 0 || pipe(p2) < 0) { perror("pipe"); return 1; }
    setvbuf(stdout, NULL, _IOLBF, 0);
    pid_t a = fork();
    if (a == 0) { close(p1[1]); close(p2[0]); party("A", "B", p1[0], p2[1], fixed); }
    pid_t b = fork();
    if (b == 0) { close(p1[0]); close(p2[1]); party("B", "A", p2[0], p1[1], 0); }
    close(p1[0]); close(p1[1]); close(p2[0]); close(p2[1]);
    int dead = 0, done = 0;
    for (int i = 0; i < 30 && done < 2; i++) {          /* wait up to 3 s */
        while (waitpid(-1, NULL, WNOHANG) > 0) done++;
        if (done < 2) usleep(100000);
    }
    if (done < 2) {                                     /* somebody is still waiting: deadlock */
        dead = 1;
        kill(a, SIGKILL); kill(b, SIGKILL);
        while (waitpid(-1, NULL, 0) > 0) ;
    }
    if (dead) printf("DEADLOCK: both processes were still waiting after 3 s; I ended them\n");
    else printf("no deadlock: both processes finished\n");
    return 0;
}
