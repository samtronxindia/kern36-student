/* th_vfork: the parent of a clone(CLONE_VM|CLONE_VFORK) child sleeps until the child
 * execs or exits; that sleep must still be ended by SIGKILL (review finding 7: it could not
 * be interrupted at all, so the process could not be killed and an exec from another thread
 * waited for ever). Here the child never execs (it pauses for ever).
 *   1  SIGKILL to the process: it ends (the child lives on, alone, in the old memory)
 *   2  another thread calls exec: it works, the vforking thread ends with the rest
 *   3  a non-fatal signal (SIGUSR1, handled) does NOT end the wait: the parent must not
 *      run on the stack the child is using */
#include "thlib.h"

long th_clone_pause(long flags, long newsp);
__asm__(".text\n.globl th_clone_pause\nth_clone_pause:\n"
        "mov $56, %eax\nxor %edx, %edx\nxor %r10d, %r10d\nxor %r8d, %r8d\nsyscall\n"
        "test %rax, %rax\njnz 1f\n"
        "2: mov $34, %eax\nsyscall\njmp 2b\n"          /* the child: pause() for ever */
        "1: ret\n");
static char stk[16384] __attribute__((aligned(16)));
static volatile long vfork_ret = 1;
static int pfd[2];
static void *vforker(void *a) {
    (void)a;
    long r = th_clone_pause(0x100 | 0x4000 | 17, (long)(stk + sizeof stk));
    vfork_ret = r;
    write(pfd[1], &r, sizeof r);                        /* returned: the child's pid */
    return 0;
}
static char *self;
static void *execer(void *a) {
    (void)a;
    struct timespec ts = { 0, 50 * 1000000L };
    nanosleep(&ts, 0);
    char *av[] = { self, "x", 0 };
    execve(self, av, 0);
    _exit(9);
}
static volatile int usr1;
static void on_usr1(int s) { (void)s; usr1++; }

static int wait_ms(pid_t p, int *st, long ms) {
    long t0 = now_ms();
    pid_t w;
    while ((w = waitpid(p, st, WNOHANG)) == 0 && now_ms() - t0 < ms) {
        struct timespec t = { 0, 10 * 1000000L };
        nanosleep(&t, 0);
    }
    return w == p;
}

int main(int argc, char **argv) {
    self = argv[0];
    if (argc > 1 && !strcmp(argv[1], "x")) return 7;     /* the exec'd image */
    for (int which = 1; which <= 3; which++) {
        pipe(pfd);
        int rep[2];
        pipe(rep);
        fflush(stdout);
        pid_t p = fork();
        if (p == 0) {
            setpgid(0, 0);                      /* the vfork child too: killed as a group below */
            signal(SIGUSR1, on_usr1);
            pthread_t t;
            pthread_create(&t, 0, vforker, 0);
            if (which == 2) pthread_create(&t, 0, execer, 0);
            if (which == 3) {
                struct timespec ts = { 0, 300 * 1000000L };
                nanosleep(&ts, 0);
                char r = vfork_ret == 1 ? 'w' : 'r';            /* still waiting? */
                write(rep[1], &r, 1);
            }
            for (;;) pause();
        }
        struct timespec ts = { 0, 150 * 1000000L };
        nanosleep(&ts, 0);
        int st = 0;
        if (which == 1) kill(p, SIGKILL);
        if (which == 3) {
            /* SIGUSR1 to the vforking thread: find it as the newest thread of p via tgkill */
            for (int tid = p + 1; tid < p + 4; tid++) raw(SYS_tgkill, p, tid, SIGUSR1, 0, 0, 0);
            char r = 0;
            read(rep[0], &r, 1);
            CHECK(r == 'w', "case 3: a handled SIGUSR1 does not end the vfork wait (%c)", r);
            kill(p, SIGKILL);
        }
        int died = wait_ms(p, &st, 2000);
        if (which == 2) CHECK(died && WIFEXITED(st) && WEXITSTATUS(st) == 7,
                              "case 2: exec from another thread while a thread waits for its vfork child: %s %#x",
                              died ? "done" : "STUCK", st);
        else CHECK(died && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL, "case %d: SIGKILL ends the vforking process: %s %#x",
                   which, died ? "ended" : "STUCK", st);
        /* the vfork child is still pausing (and, if the test failed, the process too) */
        kill(-p, SIGKILL);
        if (!died) wait_ms(p, &st, 1500);
        close(pfd[0]); close(pfd[1]); close(rep[0]); close(rep[1]);
        struct timespec t2 = { 0, 50 * 1000000L };
        nanosleep(&t2, 0);
        while (waitpid(-1, 0, WNOHANG) > 0) ;
    }
    return th_done("th_vfork");
}
