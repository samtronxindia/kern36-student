/* Signals (Linux numbers and semantics, pragmatic subset) and CPU exceptions from user mode.
 *
 * Sending only sets a bit in the target's pending mask (and wakes it from an interruptible
 * sleep), so it is safe from interrupt handlers (Ctrl+C in the tty). Delivery happens in the
 * target itself, on its way back to user mode (user_return_work -> signal_deliver): the
 * default action (terminate or ignore), or a user handler, for which we push a Linux
 * rt_sigframe on the user stack and redirect the return to the handler. The handler
 * returns into the sa_restorer trampoline, which calls rt_sigreturn to restore the saved
 * registers, signal mask and FPU state.
 *
 * Not implemented: stop/continue (SIGSTOP, SIGTSTP, SIGTTIN, SIGTTOU are ignored, SIGCONT
 * does nothing), sigaltstack, SA_RESTART (interrupted system calls return -EINTR), queued
 * real-time signals (each signal number is pending at most once), core dumps.
 *
 * Threads (thread.c): handlers are the process's (every thread holds a copy, changed
 * together), the mask and the pending set are each thread's own. A signal sent to a
 * PROCESS (kill, the terminal's Ctrl+C, SIGCHLD) is given to ONE of its threads: the one it
 * was addressed to if that one does not block it, else the first that does not, else (all
 * block it) the leader, where it stays pending. tgkill/tkill and CPU faults go to one
 * thread. A signal whose action is to terminate ends the whole process (do_exit). */
#define K36_TRACE_KERNEL
#include "../../user/include/k36_trace.h"     /* K36TR_SIG* for the trace hooks */
#include <kernel/core.h>
#include <kernel/io.h>
#include <kernel/kerrno.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/proc_internal.h>
#include <kernel/string.h>
#include <kernel/trace.h>
#include <kernel/uaccess.h>

#define SA_NOCLDWAIT 0x00000002
#define SA_SIGINFO   0x00000004
#define SA_RESTORER  0x04000000
#define SA_NODEFER   0x40000000
#define SA_RESETHAND 0x80000000UL
#define SI_USER   0
#define SI_KERNEL 0x80
#define UNBLOCKABLE (SIGBIT(SIGKILL) | SIGBIT(SIGSTOP))

void proc_wake_sleeper(struct proc *p);   /* sched.c */

static const char *const names[] = {
    "0", "SIGHUP", "SIGINT", "SIGQUIT", "SIGILL", "SIGTRAP", "SIGABRT", "SIGBUS", "SIGFPE",
    "SIGKILL", "SIGUSR1", "SIGSEGV", "SIGUSR2", "SIGPIPE", "SIGALRM", "SIGTERM", "SIGSTKFLT",
    "SIGCHLD", "SIGCONT", "SIGSTOP", "SIGTSTP", "SIGTTIN", "SIGTTOU", "SIGURG", "SIGXCPU",
    "SIGXFSZ", "SIGVTALRM", "SIGPROF", "SIGWINCH", "SIGIO", "SIGPWR", "SIGSYS",
};
const char *signal_name(int sig) {
    return sig >= 0 && sig < (int)(sizeof names / sizeof names[0]) ? names[sig] : "SIGRT";
}

/* Default action is "ignore" (stop signals too: job control stop is not supported). */
static int default_ignore(int sig) {
    return sig == SIGCHLD || sig == SIGCONT || sig == SIGURG || sig == SIGWINCH ||
           sig == SIGSTOP || sig == SIGTSTP || sig == SIGTTIN || sig == SIGTTOU;
}

static int ignored(struct proc *p, int sig) {
    uint64_t h = p->sigact[sig].handler;
    return h == SIG_IGN || (h == SIG_DFL && default_ignore(sig));
}

/* Will sig end p's process when p takes it? SIGKILL, or a signal p does not block whose
 * action is the default "terminate" (Linux sig_fatal). Such a signal also ends a killable
 * sleep (WQ_KILLABLE): the process is going to die anyway, nothing of it runs again. */
static int fatal_for(const struct proc *p, int sig) {
    if (sig == SIGKILL) return 1;
    if (p->sig_blocked & SIGBIT(sig)) return 0;
    return p->sigact[sig].handler == SIG_DFL && !default_ignore(sig);
}

/* ---- sending ----------------------------------------------------------------------------- */

/* Which thread of p's process gets a process-directed signal (see the top of the file). */
static struct proc *sig_route(struct proc *p, int sig) {
    struct proc *L = p->leader, *t;
    /* One thread: nothing to choose, unless that thread is not the leader. A leader that
     * ended (main called pthread_exit) is a ZOMBIE anchor while one other thread lives on:
     * then nthreads is 1 too, and the signal must go to that thread, not be dropped. */
    if (L->nthreads <= 1 && p == L && thread_alive(p)) return p;
    uint64_t bit = SIGBIT(sig);
    if (thread_alive(p) && (!(p->sig_blocked & bit) || sig == SIGKILL)) return p;
    for_each_thread(L, t)
        if (thread_alive(t) && (!(t->sig_blocked & bit) || sig == SIGKILL)) return t;
    if (thread_alive(L)) return L;
    for_each_thread(L, t) if (thread_alive(t)) return t;
    return p;
}

int sig_post(struct proc *p, int sig, int sender) {
    if (!p || p->kthread) return -ESRCH;
    if (sig < 1 || sig > NSIG) return -EINVAL;
    uint64_t f = irq_save();
    int r = sig_post_thread(sig_route(p, sig), sig, sender);
    irq_restore(f);
    return r;
}

int sig_post_thread(struct proc *p, int sig, int sender) {
    if (!p || p->kthread) return -ESRCH;
    if (sig < 1 || sig > NSIG) return -EINVAL;
    uint64_t f = irq_save();
    if (p->state == P_ZOMBIE || p->state == P_DEAD || p->state == P_EMBRYO) { irq_restore(f); return 0; }
    uint64_t bit = SIGBIT(sig);
    /* An ignored signal is discarded at once (unless blocked: the mask may change first). */
    if (sig != SIGKILL && !(p->sig_blocked & bit) && ignored(p, sig)) {
        if (__builtin_expect(trace_on, 0)) trace_proc_signal(p, sig, sender, K36TR_SIGR_IGNORED, 0);
        irq_restore(f);
        return 0;
    }
    if (__builtin_expect(trace_on, 0))
        trace_proc_signal(p, sig, sender, (p->sig_blocked & bit) && sig != SIGKILL ?
                          K36TR_SIGR_BLOCKED : K36TR_SIGR_PENDING, 0);
    p->sig_pending |= bit;
    p->sig_sender[sig] = sender;
    p->sig_sender_uid[sig] = 0;              /* the kernel; sys_kill fills in the sender's */
    if (p->state == P_SLEEPING &&
        ((p->sleep_intr == 1 && (!(p->sig_blocked & bit) || sig == SIGKILL)) ||
         (p->sleep_intr == WQ_KILLABLE && fatal_for(p, sig))))
        proc_wake_sleeper(p);
    irq_restore(f);
    return 0;
}

int signal_send(int pid, int sig) {
    struct proc *p = proc_by_pid(pid);
    if (!p || p->kthread) return -ESRCH;
    return sig ? sig_post(p, sig, 0) : 0;
}

int signal_send_current(int sig) {
    struct proc *p = cur_proc;
    if (!p || p->kthread) return -ESRCH;
    return sig_post_thread(p, sig, 0);
}

static int send_group(int pgid, int sig, int sender) {
    int found = 0;
    uint64_t f = irq_save();
    for (int i = 0; i < NPROC; i++) {
        struct proc *p = proc_table[i];
        if (!p || p->kthread || p != p->leader || p->pgid != pgid || p->state == P_EMBRYO ||
            p->state == P_DEAD) continue;
        found = 1;
        if (sig) sig_post(p, sig, sender);
    }
    irq_restore(f);
    return found ? 0 : -ESRCH;
}

int signal_send_pgrp(int pgid, int sig) { return send_group(pgid, sig, 0); }

int signal_fatal_pending(void) {
    struct proc *p = cur_proc;
    if (!p || p->kthread || !p->sig_pending) return 0;
    if (p->sig_pending & SIGBIT(SIGKILL)) return SIGKILL;
    for (int sig = 1; sig <= NSIG; sig++)
        if ((p->sig_pending & SIGBIT(sig)) && fatal_for(p, sig)) return sig;
    return 0;
}

int signal_pending(void) {
    struct proc *p = cur_proc;
    if (!p || p->kthread) return 0;
    return (p->sig_pending & (~p->sig_blocked | SIGBIT(SIGKILL))) != 0;
}

/* A synchronous fault: it must be delivered now, so (like Linux force_sig) a blocked or
 * ignored fault signal is unblocked and reset to the default action (terminate). */
void force_sig(int sig, int code, uint64_t addr) {
    struct proc *p = cur_proc;
    uint64_t bit = SIGBIT(sig);
    p->fault_sig = sig;
    p->fault_code = code;
    p->fault_addr = addr;
    if ((p->sig_blocked & bit) || p->sigact[sig].handler == SIG_IGN) {
        p->sig_blocked &= ~bit;
        p->sigact[sig].handler = SIG_DFL;
        thread_group_sync(p, SYNC_SIGACT);
    }
    p->sig_pending |= bit;
    p->sig_sender[sig] = 0;
    if (__builtin_expect(trace_on, 0)) trace_proc_signal(p, sig, 0, K36TR_SIGR_PENDING, 1);
}

void signal_exec_reset(struct proc *p) {
    for (int s = 1; s <= NSIG; s++) {
        if (p->sigact[s].handler != SIG_IGN) p->sigact[s].handler = SIG_DFL;
        p->sigact[s].flags = 0;
        p->sigact[s].mask = 0;
        p->sigact[s].restorer = 0;
    }
    p->fault_sig = 0;
}

/* ---- delivery ------------------------------------------------------------------------------ */

/* struct sigcontext / ucontext / siginfo / rt_sigframe, as Linux x86_64 lays them out
 * (arch/x86/include/uapi/asm/sigcontext.h, include/uapi/asm-generic/ucontext.h). */
struct k_sigcontext {
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15, rdi, rsi, rbp, rbx, rdx, rax, rcx, rsp, rip;
    uint64_t eflags;
    uint16_t cs, gs, fs, ss;
    uint64_t err, trapno, oldmask, cr2;
    uint64_t fpstate;           /* user pointer to the 512-byte FXSAVE image */
    uint64_t reserved[8];
};
struct k_ucontext {
    uint64_t flags, link;
    uint64_t ss_sp; int32_t ss_flags, pad; uint64_t ss_size;
    struct k_sigcontext mc;
    uint64_t sigmask;
};
struct k_siginfo {
    int32_t signo, errno_, code, pad;
    union {
        struct { int32_t pid; uint32_t uid; } kill;
        uint64_t addr;
        uint8_t raw[112];
    } u;
};
struct rt_sigframe {
    uint64_t pretcode;          /* the handler "returns" here: sa_restorer */
    struct k_ucontext uc;
    struct k_siginfo info;
};
_Static_assert(sizeof(struct k_sigcontext) == 256, "sigcontext layout");
_Static_assert(sizeof(struct k_ucontext) == 304, "ucontext layout");
_Static_assert(sizeof(struct k_siginfo) == 128, "siginfo layout");

static uint8_t fpbuf[512] __attribute__((aligned(16)));  /* IF=0 users only: one CPU */

/* The default action "terminate" ends the whole process, every thread of it. (Inlined in
 * signal_deliver as before signal_die_now existed: the return path of every system call
 * runs signal_deliver's prologue, and observe-vm counts getpid's instructions exactly.) */
static inline __attribute__((noreturn, always_inline)) void kill_by_signal(struct proc *p, int sig) {
    if (p->fault_sig == sig) {
        if (p == p->leader)
            kprintf("proc: pid %d (%s) killed by %s at rip %lx, addr %lx\n", p->pid, p->name,
                    signal_name(sig), p->fault_rip, p->fault_addr);
        else
            kprintf("proc: pid %d (%s) killed by %s at rip %lx, addr %lx (in thread %d)\n",
                    p->tgid, p->name, signal_name(sig), p->fault_rip, p->fault_addr, p->pid);
    }
    do_exit(sig & 0x7f);
}

/* Build the frame described in docs/process.md ("Signals") and point the return at the
 * handler: RDI = signal number, RSI = &info, RDX = &ucontext (SA_SIGINFO-style arguments are
 * passed always; a plain handler just ignores them). */
static int setup_frame(struct proc *p, struct interrupt_frame *f, int sig, struct k_sigaction *act) {
    uint64_t sp = f->rsp;
    if (sp >= USER_TOP || sp < 4096) return -EFAULT;
    sp -= 128;                                   /* skip the System V red zone */
    uint64_t fp = (sp - 512) & ~63ULL;           /* FXSAVE image, 64-byte aligned like Linux */
    uint64_t frame = ((fp - sizeof(struct rt_sigframe)) & ~15ULL) - 8; /* as if just called */

    fpu_save(fpbuf);
    if (copy_to_user((void *)fp, fpbuf, 512) < 0) return -EFAULT;

    struct rt_sigframe sf;
    memset(&sf, 0, sizeof sf);
    sf.pretcode = (act->flags & SA_RESTORER) ? act->restorer : 0;
    sf.uc.ss_flags = 2;                          /* SS_DISABLE: no sigaltstack */
    struct k_sigcontext *mc = &sf.uc.mc;
    mc->r8 = f->r8; mc->r9 = f->r9; mc->r10 = f->r10; mc->r11 = f->r11;
    mc->r12 = f->r12; mc->r13 = f->r13; mc->r14 = f->r14; mc->r15 = f->r15;
    mc->rdi = f->rdi; mc->rsi = f->rsi; mc->rbp = f->rbp; mc->rbx = f->rbx;
    mc->rdx = f->rdx; mc->rax = f->rax; mc->rcx = f->rcx; mc->rsp = f->rsp; mc->rip = f->rip;
    mc->eflags = f->rflags;
    mc->cs = (uint16_t)f->cs; mc->ss = (uint16_t)f->ss;
    mc->oldmask = p->sig_blocked;
    mc->fpstate = fp;
    sf.uc.sigmask = p->sig_blocked;
    sf.info.signo = sig;
    if (p->fault_sig == sig) {
        mc->err = p->fault_err; mc->trapno = p->fault_trap; mc->cr2 = p->fault_addr;
        sf.info.code = p->fault_code;
        sf.info.u.addr = p->fault_addr;
    } else {
        sf.info.code = SI_USER;
        sf.info.u.kill.pid = p->sig_sender[sig];
        sf.info.u.kill.uid = p->sig_sender_uid[sig];
    }
    if (copy_to_user((void *)frame, &sf, sizeof sf) < 0) return -EFAULT;

    f->rsp = frame;
    f->rip = act->handler;
    f->rdi = (uint64_t)sig;
    f->rsi = frame + __builtin_offsetof(struct rt_sigframe, info);
    f->rdx = frame + __builtin_offsetof(struct rt_sigframe, uc);
    f->rax = 0;
    f->rflags &= ~0x500ULL;                      /* DF (ABI: clear on function entry), TF */
    p->sig_blocked |= act->mask | ((act->flags & SA_NODEFER) ? 0 : SIGBIT(sig));
    p->sig_blocked &= ~UNBLOCKABLE;
    if (act->flags & SA_RESETHAND) {
        act->handler = SIG_DFL;
        act->flags &= ~SA_SIGINFO;
        thread_group_sync(p, SYNC_SIGACT);       /* the handler is the process's */
    }
    fpu_init_state(fpbuf);                       /* the handler starts with a clean FPU */
    fpu_restore(fpbuf);
    p->fault_sig = 0;
    return 0;
}

/* The current thread dies of sig, which signal_fatal_pending found, without going back to
 * user mode first (a killable sleep whose user context must not run, e.g. the vfork wait:
 * the child is using the stack). The same as delivering it: the whole process ends. */
void signal_die_now(int sig) {
    struct proc *p = cur_proc;
    p->sig_pending &= ~SIGBIT(sig);
    if (__builtin_expect(trace_on, 0)) trace_proc_sigact(p, sig, K36TR_SIGA_KILL, 0);
    kill_by_signal(p, sig);
}

int signal_deliver(struct interrupt_frame *f) {
    struct proc *p = cur_proc;
    if (!p || p->kthread) return 0;
    uint64_t ready = p->sig_pending & ~(p->sig_blocked & ~SIGBIT(SIGKILL));
    if (!ready) return 0;
    int sig = __builtin_ctzll(ready) + 1;
    p->sig_pending &= ~SIGBIT(sig);
    struct k_sigaction *act = &p->sigact[sig];
    if (sig == SIGKILL || act->handler == SIG_DFL) {
        if (sig != SIGKILL && default_ignore(sig)) {
            if (__builtin_expect(trace_on, 0)) trace_proc_sigact(p, sig, K36TR_SIGA_IGNORE, 0);
            return 1;
        }
        if (__builtin_expect(trace_on, 0)) trace_proc_sigact(p, sig, K36TR_SIGA_KILL, 0);
        kill_by_signal(p, sig);
    }
    if (act->handler == SIG_IGN) {
        if (__builtin_expect(trace_on, 0)) trace_proc_sigact(p, sig, K36TR_SIGA_IGNORE, 0);
        return 1;
    }
    if (__builtin_expect(trace_on, 0)) trace_proc_sigact(p, sig, K36TR_SIGA_HANDLER, act->handler);
    if (setup_frame(p, f, sig, act) < 0) {
        kprintf("proc: pid %d (%s): cannot deliver %s (bad user stack %lx), killed\n",
                p->pid, p->name, signal_name(sig), f->rsp);
        p->fault_sig = 0;
        do_exit(SIGSEGV);
    }
    return 2;
}

/* ---- CPU exceptions from user mode (Intel SDM Vol. 3A 6.15) ------------------------------- */

void user_exception(struct interrupt_frame *f) {
    struct proc *p = cur_proc;
    uint64_t v = f->vector;
    if (!p || p->kthread || v == 2 || v == 18) { exception_handler(f); return; } /* NMI, #MC */
    p->fault_rip = f->rip;
    p->fault_err = f->error_code;
    p->fault_trap = v;
    switch (v) {
    case 14: {                                   /* #PF */
        uint64_t addr = read_cr2(), err = f->error_code;
        int access = (err & 2) ? VM_WRITE : (err & 16) ? VM_EXEC : VM_READ;
        int r = vm_fault(p->as, addr, access | VM_SRC_USER);  /* VM_SRC_USER: for the trace */
        if (r == 0) return;
        if (r == -ENOMEM) {
            kprintf("proc: pid %d (%s) out of memory at addr %lx, killed\n", p->pid, p->name, addr);
            sig_post(p, SIGKILL, 0);
            return;
        }
        force_sig(SIGSEGV, (err & 1) ? 2 /* SEGV_ACCERR */ : 1 /* SEGV_MAPERR */, addr);
        return;
    }
    case 0:  force_sig(SIGFPE, 1 /* FPE_INTDIV */, f->rip); return;    /* #DE */
    case 1: case 3: force_sig(SIGTRAP, 1 /* TRAP_BRKPT */, f->rip); return;
    case 6:  force_sig(SIGILL, 2 /* ILL_ILLOPN */, f->rip); return;     /* #UD */
    case 16: case 19: force_sig(SIGFPE, 0, f->rip); return;             /* #MF, #XM */
    case 17: force_sig(SIGBUS, 1 /* BUS_ADRALN */, f->rip); return;     /* #AC */
    case 11: case 12: force_sig(SIGBUS, SI_KERNEL, 0); return;          /* #NP, #SS */
    default: force_sig(SIGSEGV, SI_KERNEL, 0); return;                  /* #GP, #OF, #BR, ... */
    }
}

/* A fault ON the IRETQ to user mode (only possible with a corrupted frame) happens in
 * kernel mode. The process cannot continue: kill it instead of panicking. */
int kernel_exception_fixup(struct interrupt_frame *f) {
    struct proc *p = cur_proc;
    if (f->rip != (uint64_t)user_iret || !p || p->kthread) return 0;
    kprintf("proc: pid %d (%s): fault %lu returning to user mode, killed\n", p->pid, p->name, f->vector);
    do_exit(SIGSEGV);
}

/* ---- system calls ---------------------------------------------------------------------------- */

/* May `self` send `sig` to `p`? (Linux kill_ok_by_cred, without capabilities.) Root may
 * signal anyone; otherwise the sender's real or effective uid must equal the target's real
 * or saved uid. SIGCONT is also allowed within the same session (job control). Signal 0
 * ("does it exist?") follows the same rule, as on Linux. */
static int may_signal(const struct proc *self, const struct proc *p, int sig) {
    const struct cred *s = &self->cred, *t = &p->cred;
    if (s->euid == 0) return 1;
    if (s->euid == t->suid || s->euid == t->uid || s->uid == t->suid || s->uid == t->uid) return 1;
    if (sig == SIGCONT && self->sid == p->sid) return 1;
    return 0;
}

static int post_checked(struct proc *self, struct proc *p, int sig) {
    if (!may_signal(self, p, sig)) return -EPERM;
    if (!sig) return 0;
    uint64_t fl = irq_save();
    struct proc *t = sig_route(p, sig);      /* the thread that gets it */
    int r = sig_post_thread(t, sig, self->tgid);
    if (r == 0) t->sig_sender_uid[sig] = self->cred.uid;
    irq_restore(fl);
    return r;
}

/* Send to every process of group pgid that we may signal: 0 if at least one got it, -EPERM
 * if the group exists but none may be signalled, -ESRCH if it does not exist. */
static int send_group_checked(struct proc *self, int pgid, int sig) {
    int found = 0, sent = 0;
    for (int i = 0; i < NPROC; i++) {
        struct proc *p = proc_table[i];
        if (!p || p->kthread || p != p->leader || p->pgid != pgid || p->state == P_EMBRYO ||
            p->state == P_DEAD) continue;
        found = 1;
        if (post_checked(self, p, sig) == 0) sent = 1;
    }
    return sent ? 0 : found ? -EPERM : -ESRCH;
}

long sys_kill(long pid_, long sig_, long c, long d, long e, long f) {
    (void)c; (void)d; (void)e; (void)f;
    int pid = (int)pid_, sig = (int)sig_;
    struct proc *self = cur_proc;
    if (sig < 0 || sig > NSIG) return -EINVAL;
    if (pid > 0) {
        struct proc *p = proc_by_pid(pid);
        if (!p || p->kthread) return -ESRCH;
        return post_checked(self, p, sig);
    }
    if (pid == 0) return send_group_checked(self, self->pgid, sig);
    if (pid == -1) {                         /* everyone we may signal, but init and ourselves */
        int found = 0, sent = 0;
        for (int i = 0; i < NPROC; i++) {
            struct proc *p = proc_table[i];
            if (!p || p->kthread || p != p->leader || p->pid <= 1 || p->tgid == self->tgid ||
                p->state == P_EMBRYO || p->state == P_DEAD) continue;
            found = 1;
            if (post_checked(self, p, sig) == 0) sent = 1;
        }
        return sent ? 0 : found ? -EPERM : -ESRCH;
    }
    if (pid == -2147483647 - 1) return -ESRCH;
    return send_group_checked(self, -pid, sig);
}

/* tkill(tid, sig) and tgkill(tgid, tid, sig): to one THREAD (pthread_kill, raise). The
 * permission rule is kill's. */
static long thread_kill(int tgid, int tid, int sig) {
    struct proc *self = cur_proc;
    if (sig < 0 || sig > NSIG) return -EINVAL;
    struct proc *t = proc_by_pid(tid);
    if (!t || t->kthread || (tgid > 0 && t->tgid != tgid) || !thread_alive(t)) return -ESRCH;
    if (!may_signal(self, t, sig)) return -EPERM;
    if (!sig) return 0;
    int r = sig_post_thread(t, sig, self->tgid);
    if (r == 0) t->sig_sender_uid[sig] = self->cred.uid;
    return r;
}

long sys_tkill(long tid, long sig, long c, long d, long e, long f) {
    (void)c; (void)d; (void)e; (void)f;
    if ((int)tid <= 0) return -EINVAL;
    return thread_kill(0, (int)tid, (int)sig);
}

long sys_tgkill(long tgid, long tid, long sig, long d, long e, long f) {
    (void)d; (void)e; (void)f;
    if ((int)tgid <= 0 || (int)tid <= 0) return -EINVAL;
    return thread_kill((int)tgid, (int)tid, (int)sig);
}

long sys_rt_sigaction(long sig_, long uact, long uoact, long setsize, long e, long f) {
    (void)e; (void)f;
    int sig = (int)sig_;
    struct proc *p = cur_proc;
    if (setsize != 8) return -EINVAL;
    if (sig < 1 || sig > NSIG) return -EINVAL;
    if (uact && (sig == SIGKILL || sig == SIGSTOP)) return -EINVAL;
    struct k_sigaction na, old = p->sigact[sig];
    if (uact && copy_from_user(&na, (const void *)uact, sizeof na) < 0) return -EFAULT;
    if (uoact && copy_to_user((void *)uoact, &old, sizeof old) < 0) return -EFAULT;
    if (uact) {
        na.mask &= ~UNBLOCKABLE;
        p->sigact[sig] = na;
        thread_group_sync(p, SYNC_SIGACT);       /* handlers belong to the process */
        if (ignored(p, sig)) {                   /* POSIX: discard pending, in every thread */
            struct proc *t;
            uint64_t fl = irq_save();
            p->sig_pending &= ~SIGBIT(sig);
            if (p->leader->nthreads > 1)
                for_each_thread(p, t) t->sig_pending &= ~SIGBIT(sig);
            irq_restore(fl);
        }
    }
    return 0;
}

long sys_rt_sigprocmask(long how, long uset, long uoset, long setsize, long e, long f) {
    (void)e; (void)f;
    struct proc *p = cur_proc;
    if (setsize != 8) return -EINVAL;
    uint64_t set = 0, old = p->sig_blocked;
    if (uset) {
        if (copy_from_user(&set, (const void *)uset, 8) < 0) return -EFAULT;
        if (how != 0 && how != 1 && how != 2) return -EINVAL;
    }
    if (uoset && copy_to_user((void *)uoset, &old, 8) < 0) return -EFAULT;
    if (uset) {
        if (how == 0) p->sig_blocked |= set;        /* SIG_BLOCK */
        else if (how == 1) p->sig_blocked &= ~set;  /* SIG_UNBLOCK */
        else p->sig_blocked = set;                  /* SIG_SETMASK */
        p->sig_blocked &= ~UNBLOCKABLE;
    }
    return 0;
}

long sys_rt_sigreturn(long a, long b, long c, long d, long e, long f_) {
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f_;
    struct proc *p = cur_proc;
    struct interrupt_frame *f = proc_uframe(p);
    struct k_ucontext uc;
    /* The handler's `ret` popped pretcode, so RSP points at the ucontext. */
    if (copy_from_user(&uc, (const void *)f->rsp, sizeof uc) < 0 ||
        uc.mc.rip >= USER_TOP || uc.mc.rsp >= USER_TOP) {
        kprintf("proc: pid %d (%s): bad rt_sigreturn frame at %lx, killed\n", p->pid, p->name, f->rsp);
        do_exit(SIGSEGV);
    }
    struct k_sigcontext *mc = &uc.mc;
    f->r8 = mc->r8; f->r9 = mc->r9; f->r10 = mc->r10; f->r11 = mc->r11;
    f->r12 = mc->r12; f->r13 = mc->r13; f->r14 = mc->r14; f->r15 = mc->r15;
    f->rdi = mc->rdi; f->rsi = mc->rsi; f->rbp = mc->rbp; f->rbx = mc->rbx;
    f->rdx = mc->rdx; f->rax = mc->rax; f->rcx = mc->rcx; f->rsp = mc->rsp; f->rip = mc->rip;
    f->rflags = (f->rflags & ~0x40DD5ULL) | (mc->eflags & 0x40DD5ULL);
    p->sig_blocked = uc.sigmask & ~UNBLOCKABLE;
    if (mc->fpstate && copy_from_user(fpbuf, (const void *)mc->fpstate, 512) == 0) {
        uint32_t mx;
        memcpy(&mx, fpbuf + 24, 4);
        mx &= fpu_mxcsr_mask();                  /* reserved MXCSR bits would #GP in FXRSTOR */
        memcpy(fpbuf + 24, &mx, 4);
    } else {
        fpu_init_state(fpbuf);
    }
    fpu_restore(fpbuf);
    return (long)f->rax;                         /* syscall_c stores this into RAX again */
}

long sys_pause(long a, long b, long c, long d, long e, long f) {
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
    for (;;) {
        int r = sleep_until(NULL, 1, 0);
        if (r) return -EINTR;
    }
}
