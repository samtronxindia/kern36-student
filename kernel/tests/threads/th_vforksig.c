/* th_vforksig: a signal whose action is to terminate the process (default action, not
 * blocked, no handler) ends a thread's vfork wait, as on Linux, where such a signal is
 * made fatal for the whole process at once (complete_signal). Review 2, finding 2: only
 * SIGKILL did, so Ctrl+C or kill -TERM to a program in system()/posix_spawn whose child
 * never execs did nothing. The vfork child here reads a pipe; we let it exit at the end.
 *   1  single-threaded process, SIGTERM          -> ends by SIGTERM
 *   2  main called pthread_exit, the only live thread is in the vfork wait, SIGUSR1
 *      (default action: terminate)              -> ends by SIGUSR1
 *   3  SIGINT to the process group (Ctrl+C)      -> ends by SIGINT
 *   4  SIGTERM blocked: the wait goes on until the child exits; the signal stays pending
 *      (still blocked) and the process ends normally */
#include "thlib.h"

int vf_rdfd;
char vf_buf[4];
long th_vfork_reader(long flags, long newsp);
/* the child: read(vf_rdfd, vf_buf, 1) (again on EINTR), then exit(3); no stack use */
__asm__(".text\n.globl th_vfork_reader\nth_vfork_reader:\n"
        "mov $56, %eax\nxor %edx, %edx\nxor %r10d, %r10d\nxor %r8d, %r8d\nsyscall\n"
        "test %rax, %rax\njnz 1f\n"
        "3: xor %eax, %eax\nmov vf_rdfd(%rip), %edi\nlea vf_buf(%rip), %rsi\nmov $1, %edx\nsyscall\n"
        "cmp $-4, %rax\nje 3b\n"
        "mov $60, %eax\nmov $3, %edi\nsyscall\nhlt\n"
        "1: ret\n");
static char stk[16384] __attribute__((aligned(16)));
static void *vforker(void *a) {
    (void)a;
    th_vfork_reader(0x100 | 0x4000 | 17, (long)(stk + sizeof stk));
    return 0;
}
static void msleep(long ms) { struct timespec t = { ms / 1000, ms % 1000 * 1000000L }; nanosleep(&t, 0); }
static int wait_ms(pid_t p, int *st, long ms) {
    long t0 = now_ms();
    pid_t w;
    while ((w = waitpid(p, st, WNOHANG)) == 0 && now_ms() - t0 < ms) msleep(10);
    return w == p;
}

int main(void) {
    static const int sigs[5] = { 0, SIGTERM, SIGUSR1, SIGINT, SIGTERM };
    signal(SIGPIPE, SIG_IGN);                   /* the vfork child may be gone (case 3) */
    for (int which = 1; which <= 4; which++) {
        int pp[2];
        pipe(pp);
        vf_rdfd = pp[0];
        fflush(stdout);
        pid_t p = fork();
        if (p == 0) {
            setpgid(0, 0);
            close(pp[1]);
            if (which == 4) {
                sigset_t s;
                sigemptyset(&s);
                sigaddset(&s, SIGTERM);
                sigprocmask(SIG_BLOCK, &s, 0);
            }
            if (which == 2) { pthread_t t; pthread_create(&t, 0, vforker, 0); pthread_exit(0); }
            vforker(0);
            _exit(0);
        }
        close(pp[0]);
        msleep(200);
        if (which == 3) kill(-p, SIGINT); else kill(p, sigs[which]);
        int st = 0, died = wait_ms(p, &st, 1500);
        if (which < 4)
            CHECK(died && WIFSIGNALED(st) && WTERMSIG(st) == sigs[which], "case %d: signal %d ends the vfork wait: %s %#x",
                  which, sigs[which], died ? "ended" : "STILL WAITING", st);
        else
            CHECK(!died, "case 4: a blocked SIGTERM does not end the vfork wait (%s)", died ? "ended" : "waits");
        write(pp[1], "q", 1);                   /* the vfork child exits */
        if (!died) died = wait_ms(p, &st, 2000);
        if (which == 4)
            CHECK(died && WIFEXITED(st) && WEXITSTATUS(st) == 0, "case 4: then it goes on and exits: %#x", st);
        if (!died) { kill(-p, SIGKILL); waitpid(p, &st, 0); }
        close(pp[1]);
        msleep(50);
        while (waitpid(-1, 0, WNOHANG) > 0) ;
    }
    return th_done("th_vforksig");
}
