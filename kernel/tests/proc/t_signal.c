#ifndef KFS_KERNEL /* user-space test: empty in the kernel build (see wrap.sh) */
/* Signals: handlers (with siginfo and ucontext), masks, default actions, SIG_IGN, SIGKILL,
 * SA_RESETHAND, SIGSEGV handler that repairs the fault, SIGCHLD, EINTR from blocking calls,
 * process-group kill, register preservation across a handler. */
#include "tlib.h"

struct siginfo_k { int signo, errno_, code, pad; union { struct { int pid; unsigned uid; } k; void *addr; } u; };

static volatile int got_usr1, got_usr2, got_chld, segv_count, last_sig, order[4], norder;
static volatile int info_pid, info_code;
static volatile void *segv_addr;
static volatile long *fixpage;

static void h_usr1(int sig) { got_usr1++; last_sig = sig; order[norder++ & 3] = sig; }
static void h_usr2(int sig) { got_usr2++; order[norder++ & 3] = sig; }
static void h_info(int sig, struct siginfo_k *si, void *uc) {
    (void)sig;
    info_pid = si->u.k.pid;
    info_code = si->code;
    if (!uc) info_code = -1;
}
static void h_nested(int sig) {
    order[norder++ & 3] = sig;
    t_kill(t_getpid(), SIGUSR2);                  /* delivered inside this handler */
    order[norder++ & 3] = 100;
}
static void h_segv(int sig, struct siginfo_k *si, void *uc) {
    (void)sig; (void)uc;
    segv_count++;
    segv_addr = si->u.addr;
    t_mprotect((void *)fixpage, 4096, PROT_READ | PROT_WRITE);   /* repair; the write is retried */
}
static void h_chld(int sig) { (void)sig; got_chld++; }
static void h_clobber(int sig) {
    (void)sig;
    __asm__ volatile("mov $-1, %%rbx; mov $-1, %%r12; mov $-1, %%r13; mov $-1, %%r14; mov $-1, %%r15"
                     ::: "rbx", "r12", "r13", "r14", "r15");
    got_usr1++;
}

static void spin_forever(void *a) { (void)a; unsigned long all = ~0UL; t_sigprocmask(2, &all, 0); for (;;) ; }

int main(void) {
    long me = t_getpid();

    /* a handler runs and returns; the system call that raised it returns normally */
    CHECKEQ(install(SIGUSR1, (void *)h_usr1, 0), 0);
    CHECKEQ(t_kill(me, SIGUSR1), 0);
    CHECKEQ(got_usr1, 1);
    CHECKEQ(last_sig, SIGUSR1);

    /* siginfo: sender pid, SI_USER, ucontext pointer */
    install(SIGUSR2, (void *)h_info, SA_SIGINFO);
    t_kill(me, SIGUSR2);
    CHECKEQ(info_pid, me);
    CHECKEQ(info_code, 0);

    /* blocking defers delivery until unblocked */
    unsigned long set = 1UL << (SIGUSR1 - 1), old = 0;
    CHECKEQ(t_sigprocmask(0, &set, &old), 0);
    t_kill(me, SIGUSR1);
    CHECKEQ(got_usr1, 1);
    CHECKEQ(t_sigprocmask(1, &set, 0), 0);
    CHECKEQ(got_usr1, 2);
    CHECKEQ(t_sigprocmask(7, &set, 0), -EINVAL);
    CHECKEQ(sc4(SYS_rt_sigprocmask, 0, &set, 0, 4), -EINVAL);
    CHECKEQ(t_sigprocmask(0, (unsigned long *)8, 0), -EFAULT);

    /* nested delivery: SIGUSR2 raised inside the SIGUSR1 handler runs inside it */
    install(SIGUSR1, (void *)h_nested, 0);
    install(SIGUSR2, (void *)h_usr2, 0);
    norder = 0;
    t_kill(me, SIGUSR1);
    CHECK(norder == 3 && order[0] == SIGUSR1 && order[1] == SIGUSR2 && order[2] == 100);

    /* callee-saved registers survive a handler that clobbers them */
    install(SIGUSR1, (void *)h_clobber, 0);
    got_usr1 = 0;
    unsigned long r[5];
    __asm__ volatile("mov %[pid], %%rdi\n push %%rbx\n"
                     "mov $11, %%rbx; mov $12, %%r12; mov $13, %%r13; mov $14, %%r14; mov $15, %%r15\n"
                     "mov $10, %%esi; mov $62, %%eax; syscall\n"
                     "mov %%rbx, 0(%%rdx); mov %%r12, 8(%%rdx); mov %%r13, 16(%%rdx); mov %%r14, 24(%%rdx); mov %%r15, 32(%%rdx)\n pop %%rbx"
                     : : [pid] "m"(me), "d"(r) : "rax", "rcx", "rsi", "rdi", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15", "memory");
    CHECKEQ(got_usr1, 1);
    CHECK(r[0] == 11 && r[1] == 12 && r[2] == 13 && r[3] == 14 && r[4] == 15);

    /* SA_RESETHAND: the second signal takes the default action */
    long pid = t_fork();
    if (pid == 0) {
        install(SIGUSR1, (void *)h_usr1, SA_RESETHAND);
        got_usr1 = 0;
        t_kill(t_getpid(), SIGUSR1);
        if (got_usr1 != 1) t_exit(1);
        t_kill(t_getpid(), SIGUSR1);
        t_exit(2);
    }
    int st;
    t_wait4(pid, &st, 0);
    CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGUSR1);

    /* SIGSEGV handler repairs the fault, the faulting write is retried */
    fixpage = t_mmap(0, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS);
    install(SIGSEGV, (void *)h_segv, SA_SIGINFO);
    fixpage[3] = 99;
    CHECKEQ(segv_count, 1);
    CHECKEQ((long)segv_addr, (long)&fixpage[3]);
    CHECKEQ(fixpage[3], 99);
    install(SIGSEGV, SIG_DFL, 0);

    /* default actions */
    pid = t_fork();
    if (pid == 0) { sleep_ms(1000); t_exit(0); }
    t_kill(pid, SIGTERM);
    t_wait4(pid, &st, 0);
    CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM);
    pid = t_fork();
    if (pid == 0) {
        struct k_sigaction ign = { SIG_IGN, 0, 0, 0 };
        t_sigaction(SIGTERM, &ign, 0);
        t_kill(t_getpid(), SIGTERM);
        t_kill(t_getpid(), SIGCHLD);      /* default: ignore */
        t_kill(t_getpid(), SIGWINCH);
        t_exit(0);
    }
    t_wait4(pid, &st, 0);
    CHECKEQ(st, 0);
    /* SIGKILL: cannot be caught, ignored or blocked */
    struct k_sigaction ign = { SIG_IGN, 0, 0, 0 };
    CHECKEQ(t_sigaction(SIGKILL, &ign, 0), -EINVAL);
    CHECKEQ(t_sigaction(19, &ign, 0), -EINVAL);
    CHECKEQ(t_sigaction(0, &ign, 0), -EINVAL);
    CHECKEQ(t_sigaction(65, &ign, 0), -EINVAL);
    CHECKEQ(sc4(SYS_rt_sigaction, SIGUSR1, &ign, 0, 16), -EINVAL);
    CHECKEQ(t_sigaction(SIGUSR1, (void *)1, 0), -EFAULT);
    pid = t_fork();
    if (pid == 0) spin_forever(0);
    sleep_ms(30);
    t_kill(pid, SIGKILL);
    t_wait4(pid, &st, 0);
    CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL);

    /* kill errors */
    CHECKEQ(t_kill(99999, 0), -ESRCH);
    CHECKEQ(t_kill(me, 65), -EINVAL);
    CHECKEQ(t_kill(me, -1), -EINVAL);
    CHECKEQ(t_kill(-99999, SIGTERM), -ESRCH);
    CHECKEQ(sc2(SYS_tkill, me, 0), 0);
    CHECKEQ(sc3(SYS_tgkill, me, me, 0), 0);
    CHECKEQ(sc3(SYS_tgkill, me, 1, 0), -ESRCH);

    /* kill a whole process group */
    long leader = t_fork();
    if (leader == 0) {
        sc2(SYS_setpgid, 0, 0);
        if (t_fork() == 0) { sleep_ms(5000); t_exit(0); }
        sleep_ms(5000);
        t_exit(0);
    }
    sc2(SYS_setpgid, leader, leader);
    sleep_ms(50);
    CHECKEQ(t_kill(-leader, SIGTERM), 0);
    t_wait4(leader, &st, 0);
    CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM);

    /* SIGCHLD with a handler */
    install(SIGCHLD, (void *)h_chld, 0);
    pid = t_fork();
    if (pid == 0) t_exit(0);
    t_wait4(pid, &st, 0);
    sleep_ms(10);
    CHECK(got_chld >= 1);
    install(SIGCHLD, SIG_DFL, 0);

    /* EINTR: nanosleep, pause and wait4 interrupted by a signal from a child */
    install(SIGUSR1, (void *)h_usr1, 0);
    got_usr1 = 0;
    pid = t_fork();
    if (pid == 0) { sleep_ms(50); t_kill(t_getppid(), SIGUSR1); t_exit(0); }
    struct timespec req = { 2, 0 }, rem = { 0, 0 };
    long t0 = now_ms();
    CHECKEQ(t_nanosleep(&req, &rem), -EINTR);
    long el = now_ms() - t0;
    CHECK(el < 1000);
    CHECK(rem.tv_sec >= 1);
    CHECKEQ(got_usr1, 1);
    t_wait4(pid, &st, 0);
    pid = t_fork();
    if (pid == 0) { sleep_ms(50); t_kill(t_getppid(), SIGUSR1); t_exit(0); }
    CHECKEQ(sc0(SYS_pause), -EINTR);
    CHECKEQ(got_usr1, 2);
    long slow = t_fork();
    if (slow == 0) { sleep_ms(400); t_exit(0); }
    pid = t_fork();
    if (pid == 0) { sleep_ms(50); t_kill(t_getppid(), SIGUSR1); t_exit(0); }
    CHECKEQ(t_wait4(slow, &st, 0), -EINTR);
    CHECKEQ(t_wait4(slow, &st, 0), slow);
    t_wait4(pid, &st, 0);

    while (t_wait4(-1, &st, WNOHANG) > 0) ;              /* children the group kill left */

    /* wait4 woken by a signal looks at the children again before it says EINTR (Linux): with
     * a SIGCHLD handler the child it slept for is returned; with SA_NOCLDWAIT as well the
     * child is gone by itself and the result is ECHILD. The handler runs in both cases. */
    install(SIGCHLD, (void *)h_chld, 0);
    got_chld = 0;
    pid = t_fork();
    if (pid == 0) { sleep_ms(50); t_exit(7); }
    CHECKEQ(t_wait4(pid, &st, 0), pid);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 7);
    CHECKEQ(got_chld, 1);
    install(SIGCHLD, (void *)h_chld, 0x2 /* SA_NOCLDWAIT */);
    pid = t_fork();
    if (pid == 0) { sleep_ms(50); t_exit(0); }
    CHECKEQ(t_wait4(-1, &st, 0), -ECHILD);
    CHECKEQ(got_chld, 2);
    /* two children: the first SIGCHLD leaves one running, so that wait is interrupted */
    slow = t_fork();
    if (slow == 0) { sleep_ms(400); t_exit(0); }
    pid = t_fork();
    if (pid == 0) { sleep_ms(50); t_exit(0); }
    CHECKEQ(t_wait4(-1, &st, 0), -EINTR);
    CHECKEQ(t_wait4(-1, &st, 0), -ECHILD);
    CHECKEQ(got_chld, 4);
    install(SIGCHLD, SIG_DFL, 0);

    /* a signal handler with a broken stack kills the process cleanly */
    pid = t_fork();
    if (pid == 0) {
        install(SIGUSR1, (void *)h_usr1, 0);
        __asm__ volatile("mov $0x1000, %%rsp\n mov $39, %%eax\n syscall\n mov %%rax, %%rdi\n mov $10, %%esi\n mov $62, %%eax\n syscall\n ud2" ::: "memory");
    }
    t_wait4(pid, &st, 0);
    CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV);
    return t_failures ? 1 : 0;
}
#endif
