/* proc-signal - signals: sent, handled, ignored, default action
 *
 * What it shows: the parent installs a handler for SIGUSR1 and ignores SIGINT. Its child
 * (1) sends the parent SIGUSR1: the kernel marks it pending, and the next time the parent
 * returns to user mode the kernel runs the handler instead of the code it was in;
 * (2) sends the parent SIGINT: ignored, discarded at once. Then the parent sends the child
 * SIGTERM, for which the child has no handler: the default action terminates it, and
 * wait() reports "killed by SIGTERM". OSTEP chapter 5 (5.5 "other parts of the API":
 * kill, signal); chapter 6 for "returns to user mode".
 *
 * Run it under:  narrate -k signal,exit,wait /usr/demo/proc-signal
 * What to point at: "sends SIGUSR1 ...; pending until it next returns to user mode",
 * "its handler at 0x... runs", "it ignores it: discarded", "the default action
 * terminates it". */
#include <signal.h>
#include "demo.h"

static volatile sig_atomic_t got;
static void on_usr1(int sig) { (void)sig; got++; }

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    signal(SIGUSR1, on_usr1);
    signal(SIGINT, SIG_IGN);
    pid_t parent = getpid();
    fflush(stdout);
    pid_t c = fork();
    if (c < 0) { perror("fork"); return 1; }
    if (c == 0) {
        signal(SIGINT, SIG_DFL);
        signal(SIGUSR1, SIG_DFL);
        printf("child %d: sending SIGUSR1 to my parent %d\n", (int)getpid(), (int)parent);
        kill(parent, SIGUSR1);
        demo_sleep(100);
        printf("child %d: sending SIGINT to my parent (it ignores SIGINT)\n", (int)getpid());
        kill(parent, SIGINT);
        for (;;) demo_sleep(1000);       /* until the parent's SIGTERM ends it */
    }
    while (!got) demo_sleep(10);
    printf("parent %d: my SIGUSR1 handler ran (%d time)\n", (int)getpid(), (int)got);
    demo_sleep(300);
    printf("parent: sending SIGTERM to the child %d (no handler: default action)\n", (int)c);
    kill(c, SIGTERM);
    int st;
    waitpid(c, &st, 0);
    if (WIFSIGNALED(st)) printf("parent: the child was killed by signal %d (SIGTERM)\n", WTERMSIG(st));
    else printf("parent: the child exited with %d\n", WEXITSTATUS(st));
    return 0;
}
