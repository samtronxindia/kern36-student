/* Process core internals: struct proc and the functions shared between kernel/proc/,
 * kernel/sched/, kernel/mm/uaccess.c and kernel/arch/x86_64/. Owned by PROCESS CORE.
 * Other subsystems use <kernel/proc.h> and <kernel/sched.h> only. */
#ifndef KERNEL_PROC_INTERNAL_H
#define KERNEL_PROC_INTERNAL_H
#include <stdint.h>
#include <kernel/irq.h>
#include <kernel/proc.h>
#include <kernel/sched.h>
#include <kernel/sched_policy.h>
#include <kernel/vm.h>

#define NPROC        288   /* process table slots (user processes + kernel threads) */
#define NPROC_USER   256   /* fork fails with -EAGAIN beyond this many user processes */
#define FRAME_SIZE   ((uint64_t)sizeof(struct interrupt_frame))  /* 176 */
#define SYSCALL_VECTOR 0x100 /* struct interrupt_frame.vector for a system call frame */

enum proc_state { P_UNUSED, P_EMBRYO, P_RUNNABLE, P_SLEEPING, P_ZOMBIE, P_DEAD };

#define NSIG 64
struct k_sigaction { uint64_t handler, flags, restorer, mask; }; /* Linux kernel layout */
struct k_rlimit { uint64_t cur, max; };
#define NRLIMIT 16

struct proc {
    uint8_t fpu[512] __attribute__((aligned(16))); /* FXSAVE image while switched out */
    uint64_t ctx_rsp;            /* saved kernel RSP while switched out (switch_context) */
    uint64_t kstack_top;
    int slot, pid, ppid, pgid, sid;
    int state;
    int kthread;                 /* no user address space */
    unsigned kflags;             /* KTHREAD_* */
    char name[32];
    struct cred cred;
    struct addr_space *as;
    void *io;                    /* the I/O subsystem's per-process state */
    struct proc *parent;
    uint64_t fs_base, gs_base;
    int exit_status;             /* wait(2) status word once a zombie */
    struct wait_queue child_wq;  /* this process sleeps here in wait4 */

    /* sleeping */
    struct wait_queue *wq;       /* queue we sleep on (NULL if none) */
    struct proc *wq_next;
    int sleep_intr, timed_out;
    uint64_t wake_at_ns;         /* 0 = no timeout */

    struct sched_data sd;
    uint64_t cpu_ticks, start_ms;

    /* signals: bit (sig-1) */
    uint64_t sig_pending, sig_blocked;
    struct k_sigaction sigact[NSIG + 1];
    int32_t sig_sender[NSIG + 1];
    uint32_t sig_sender_uid[NSIG + 1]; /* real uid of the sender (siginfo si_uid), milestone 4 */
    int fault_sig, fault_code;   /* synchronous fault being delivered (for the log / siginfo) */
    uint64_t fault_rip, fault_addr, fault_err, fault_trap;

    struct k_rlimit rlim[NRLIMIT];

    /* Grading support (kernel/proc/watch.c): inherited by fork, kept by exec. */
    uint32_t watch_session;      /* k36_watch session this process belongs to; 0 = not watched */
    int watch_parent;            /* pid of the process that forked this one (never re-parented) */
    uint16_t watch_calls[4];     /* this image's pipe / fork / dup calls (K36_WATCH_* indexes) */
    uint32_t labflags;           /* PROC_LAB_* switches (<kernel/proc.h>) */

    /* CPU time split (kernel/proc/acct.c, for top and time): ticks charged while in user
     * mode / in the kernel, and the totals of waited-for children (wait4's rusage). */
    uint64_t uticks, sticks, cuticks, csticks;
    /* Kernel tracing (kernel/trace/trace.c): traced while equal to the session's
     * generation number; 0 = not traced. Kept by exec, inherited by fork if the session
     * follows children (K36TR_FOLLOW). */
    uint32_t trace_gen;
    /* Scheduling and process events (kernel/trace/trace_sched.c) and pacing
     * (kernel/sched/sched.c): written only while tracing is on, except ready_seq. */
    uint64_t ready_seq;          /* order in which it last joined the ready queue */
    uint64_t tr_ready_ns;        /* when it last became ready / was last picked / blocked */
    uint64_t tr_run_ns;
    uint64_t tr_block_ns;
    uint64_t tr_exit_ns;         /* when it became a zombie */
    int64_t tr_wait_arg;         /* the K36TR_WAIT_* detail of its current/last sleep */
    int64_t tr_hint_arg;         /* trace_wait_hint() for the next sleep */
    uint8_t tr_wait, tr_hint;    /* K36TR_WAIT_* (tr_hint: +1, 0 = no hint) */
    uint8_t tr_ran;              /* has been picked to run at least once */
    uint8_t tr_wake_sig;         /* woken by a signal (proc_wake_sleeper) */
    int16_t tr_level;            /* last priority level reported (SCHED_PRIO), -1 unknown */
    uint8_t pace_deferred;       /* pacing: woke up during a hold, not given to the policy yet */
    struct proc *pace_next;      /* pacing: the deferred list */

    /* Threads (kernel/proc/thread.c, docs/process.md "Threads"). Every thread is a struct
     * proc of its own: the scheduler, the policies and the wait queues see threads only.
     * `pid` is the thread's id (gettid), `tgid` the id of its process (getpid) = the pid
     * of the group leader, the thread that called exec. The threads of one process share
     * `as` and `io` (reference counted) and hold copies of everything else the process
     * owns (credentials, handlers, limits, group, parent), which the system calls that
     * change them copy to every thread (thread_group_sync). Own per thread: registers,
     * kernel stack, FPU state, fs_base (TLS), signal mask and pending signals, times. */
    int tgid;
    struct proc *leader;         /* the group leader (itself in a single-threaded process) */
    uint64_t clear_child_tid;    /* CLONE_CHILD_CLEARTID / set_tid_address: 0 + wake at exit */
    uint64_t robust_list;        /* set_robust_list: stored only */
    uint64_t futex_key[2];       /* while asleep in futex_wait: what it waits on */
    uint32_t futex_bitset;
    uint8_t futex_hint;          /* K36_FUTEX_HINT_* the C library passed (for lockwatch) */
    /* Leader only (the process): */
    int nthreads;                /* threads that have not exited yet, the leader included */
    int group_exit;              /* GROUP_EXITING: exit_group/fatal signal; GROUP_EXEC: exec */
    int group_status;            /* the wait status of an exit_group / fatal signal */
    struct wait_queue thread_wq; /* exec sleeps here until the other threads have ended */
    uint64_t dead_uticks, dead_sticks, dead_ticks; /* CPU time of threads that have ended */
    /* vfork through clone(CLONE_VM|CLONE_VFORK) (musl's posix_spawn and system): */
    struct proc *vfork_parent;   /* child: the thread asleep until we exec or exit */
    int vfork_done;              /* parent: the child has let go of our memory */
    struct wait_queue vfork_wq;  /* parent sleeps here */
};
#define GROUP_EXITING 1
#define GROUP_EXEC    2

/* ---- proc.c ---- */
extern struct proc *proc_table[NPROC];
extern struct proc *cur_proc;
struct proc *proc_by_pid(int pid);
struct proc *proc_alloc(int kthread);       /* EMBRYO, with pid, kernel stack; NULL if full */
void proc_free(struct proc *p);             /* release a ZOMBIE/DEAD/EMBRYO process */
int proc_user_count(void);
__attribute__((noreturn)) void do_exit(int wait_status);     /* the whole process (exit_group) */
__attribute__((noreturn)) void thread_exit(int wait_status); /* the calling thread (exit) */
long do_fork(void);
long fork_common(int share_vm, struct proc **child);   /* child made but not yet runnable */
void signal_die_now(int sig) __attribute__((noreturn));   /* signal.c */
void proc_vfork_release(struct proc *p);    /* exec/exit of a vfork child wakes the parent */
static inline struct interrupt_frame *proc_uframe(struct proc *p) {
    return (struct interrupt_frame *)(p->kstack_top - FRAME_SIZE);
}
void proc_set_user_entry(struct proc *p);   /* first switch_context goes to user mode */
void proc_replace_init(struct proc *old, struct proc *new_);  /* exec takeover of PID 1 */

/* ---- thread.c (threads: clone, futex, thread groups) ---- */
/* Has t not exited yet? (A leader whose own thread ended is a ZOMBIE while the others run.) */
static inline int thread_alive(const struct proc *t) {
    return t->state == P_RUNNABLE || t->state == P_SLEEPING;
}
/* Every struct proc of p's process (threads; the exited leader too), with t. */
#define for_each_thread(p, t)                                                                \
    for (int t##_i = 0; t##_i < NPROC; t##_i++)                                              \
        if (((t) = proc_table[t##_i]) && (t)->tgid == (p)->tgid && !(t)->kthread &&          \
            (t)->state != P_EMBRYO && (t)->state != P_DEAD && (t)->state != P_UNUSED)
#define SYNC_CRED   1u           /* thread_group_sync: credentials */
#define SYNC_SIGACT 2u           /* signal handlers */
#define SYNC_RLIM   4u           /* resource limits */
#define SYNC_PGRP   8u           /* process group and session */
#define SYNC_NAME  16u           /* program name */
void thread_group_sync(struct proc *p, unsigned what);  /* copy p's shared state to its group */
void thread_kill_others(struct proc *p);    /* SIGKILL to every other live thread of p's group */
void thread_exec_takeover(struct proc *p);  /* exec: end the other threads, p becomes the leader */
void thread_group_times(const struct proc *p, uint64_t *ticks, uint64_t *u, uint64_t *s);
char thread_group_state(const struct proc *p, int *intr); /* 'R' 'S' 'Z' of the whole process */
void as_put(struct proc *p, struct addr_space *as, int why); /* drop a reference (TRACE_VM_REL_*) */
int futex_wake_addr(struct addr_space *as, uint64_t uaddr, int n);  /* thread exit: ctid */

/* ---- acct.c (CPU time accounting) ---- */
void proc_account_tick(struct proc *p);     /* every timer tick, interrupt context */

/* ---- watch.c (grading support) ---- */
void watch_fork(struct proc *parent, struct proc *child);   /* also copies labflags */
void watch_exec(struct proc *p, const char *newname);       /* before p->name changes */
void watch_exit(struct proc *p);

/* ---- cred.c ---- */
/* Credentials after executing a file (set-user-ID / set-group-ID bits); 1 = AT_SECURE. */
int cred_exec(const struct cred *old, uint32_t mode, uint32_t uid, uint32_t gid, struct cred *out);

/* ---- exec.c ---- */
struct exec_args { char *buf; size_t len, cap; int argc, envc; };
int exec_args_add(struct exec_args *a, const char *s, size_t n);
int exec_image(struct proc *p, const char *path, struct exec_args *args);

/* ---- signal.c ---- */
#define SIGHUP 1
#define SIGINT 2
#define SIGQUIT 3
#define SIGILL 4
#define SIGTRAP 5
#define SIGABRT 6
#define SIGBUS 7
#define SIGFPE 8
#define SIGKILL 9
#define SIGUSR1 10
#define SIGSEGV 11
#define SIGUSR2 12
#define SIGPIPE 13
#define SIGALRM 14
#define SIGTERM 15
#define SIGCHLD 17
#define SIGCONT 18
#define SIGSTOP 19
#define SIGTSTP 20
#define SIGTTIN 21
#define SIGTTOU 22
#define SIGURG 23
#define SIGWINCH 28
#define SIG_DFL 0
#define SIG_IGN 1
#define SIGBIT(s) (1ULL << ((s) - 1))
int sig_post(struct proc *p, int sig, int sender);  /* irq-safe; to p's PROCESS (any thread) */
int sig_post_thread(struct proc *t, int sig, int sender); /* irq-safe; to thread t itself */
void force_sig(int sig, int code, uint64_t addr);   /* synchronous fault in the current process */
int signal_deliver(struct interrupt_frame *f);       /* 0 none, 1 handled/ignored, 2 handler frame built */
void signal_exec_reset(struct proc *p);
void user_exception(struct interrupt_frame *f);       /* CPU exception from user mode */
int kernel_exception_fixup(struct interrupt_frame *f);/* 1 if handled (fault on the iretq to user) */
const char *signal_name(int sig);

/* ---- sched.c ---- */
extern volatile int need_resched;
void sched_init(const char *policy_name);
void sched_start(struct proc *idle) __attribute__((noreturn));
void sched_make_runnable(struct proc *p);   /* irq-safe: wake / first start */
void sched_switch(void);                    /* IF=0; caller already updated state + policy */
void sched_preempt(void);                   /* IF=0 */
void sched_block_exit(void) __attribute__((noreturn)); /* IF=0; state already ZOMBIE/DEAD */
void sched_finish_switch(void);
void sched_timer_tick(void);                /* timer interrupt */
void proc_wake_sleeper(struct proc *p);       /* irq-safe */
void wq_wake_this(struct wait_queue *wq, struct proc *p);  /* wake p, asleep on wq; irq-safe */
void wq_move(struct wait_queue *from, struct wait_queue *to, struct proc *p); /* IF=0 */
int sleep_until(struct wait_queue *wq, int intr, uint64_t deadline_ns);
const struct sched_policy *sched_current_policy(void);
struct proc *sched_idle(void);
void proc_selftest_start(void);             /* selftest.c: proctest=kthread */

/* ---- arch (kernel/arch/x86_64/usermode.c, uentry.S) ---- */
void arch_user_init(void);                  /* syscall MSRs + FPU/SSE */
void cpu_set_kernel_stack(uint64_t top);    /* TSS.RSP0 + syscall stack */
void switch_context(uint64_t *save_rsp, uint64_t new_rsp);
void user_entry_trampoline(void);
void kthread_trampoline(void);
extern char user_iret[];
void fpu_save(void *area);
void fpu_restore(const void *area);
void fpu_init_state(void *area);            /* clean state: FNINIT + MXCSR 0x1F80, XMM zero */
uint32_t fpu_mxcsr_mask(void);
void arch_set_fs_base(uint64_t v);
void arch_set_gs_base(uint64_t v);
void user_return_work(struct interrupt_frame *f);
void kernel_return_work(struct interrupt_frame *f);
void machine_restart(void) __attribute__((noreturn));
void machine_power_off(void) __attribute__((noreturn));
void machine_halt(void) __attribute__((noreturn));
uint64_t random_u64(void);
const char *random_source(void);
#endif
