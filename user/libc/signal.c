/* signal.c - signal handling.
 *
 * The kernel's rt_sigaction takes a struct with the handler, flags, a RESTORER address and
 * an 8-byte mask. When a handler returns, it "returns" to the restorer, a tiny piece of code
 * that makes the rt_sigreturn system call; the kernel then restores the registers it saved
 * on the user stack before calling the handler. We always supply our restorer, __restore_rt
 * (below), and set SA_RESTORER. */
#include <signal.h>
#include <errno.h>
#include <string.h>
#include <unistd.h>
#include "internal.h"

struct kernel_sigaction {
    void *handler;
    unsigned long flags;
    void (*restorer)(void);
    unsigned long mask;
};

void __restore_rt(void);
__asm__(".text\n"
        ".globl __restore_rt\n"
        ".type __restore_rt, @function\n"
        "__restore_rt:\n"
        "    mov $15, %rax\n"      /* SYS_rt_sigreturn */
        "    syscall\n"
        "    hlt\n"
        ".size __restore_rt, . - __restore_rt\n");

int sigaction(int sig, const struct sigaction *restrict act, struct sigaction *restrict old) {
    struct kernel_sigaction k, ko;
    if (act) {
        k.handler = (void *)act->sa_handler;
        k.flags = (unsigned long)(unsigned)act->sa_flags | SA_RESTORER;
        k.restorer = __restore_rt;
        k.mask = act->sa_mask.sig;
    }
    long r = __sc4(SYS_rt_sigaction, sig, act ? &k : 0, old ? &ko : 0, 8);
    if (r < 0) return (int)__sys_ret(r);
    if (old) {
        old->sa_handler = (sighandler_t)ko.handler;
        old->sa_flags = (int)ko.flags;
        old->sa_restorer = ko.restorer;
        old->sa_mask.sig = ko.mask;
    }
    return 0;
}

/* BSD semantics: the handler stays installed and interrupted system calls restart. */
sighandler_t signal(int sig, sighandler_t handler) {
    struct sigaction sa, old;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = handler;
    sa.sa_flags = SA_RESTART;
    if (sigaction(sig, &sa, &old) < 0) return SIG_ERR;
    return old.sa_handler;
}

int sigprocmask(int how, const sigset_t *restrict set, sigset_t *restrict old) {
    return (int)__sys_ret(__sc4(SYS_rt_sigprocmask, how, set, old, 8));
}

int sigemptyset(sigset_t *s) { s->sig = 0; return 0; }
int sigfillset(sigset_t *s) { s->sig = ~0ul; return 0; }
int sigaddset(sigset_t *s, int sig) {
    if (sig < 1 || sig > 64) { errno = EINVAL; return -1; }
    s->sig |= 1ul << (sig - 1);
    return 0;
}
int sigdelset(sigset_t *s, int sig) {
    if (sig < 1 || sig > 64) { errno = EINVAL; return -1; }
    s->sig &= ~(1ul << (sig - 1));
    return 0;
}
int sigismember(const sigset_t *s, int sig) {
    if (sig < 1 || sig > 64) { errno = EINVAL; return -1; }
    return (s->sig >> (sig - 1)) & 1;
}

/* To the calling THREAD, as POSIX asks (pthread_kill(pthread_self(), sig)): with kill, a
 * process with several threads could have the signal taken by another one. The system call
 * is made directly so that a program without threads does not link pthread.c. */
int raise(int sig) { return (int)__sys_ret(__sc3(SYS_tgkill, getpid(), __sc0(SYS_gettid), sig)); }
