/* Processes: the process table, creation (fork, PID 1), exit, wait, identifiers.
 *
 * Life cycle:  EMBRYO -(fork/exec done)-> RUNNABLE <-> SLEEPING -(exit)-> ZOMBIE -(wait)-> freed
 * A ZOMBIE keeps only its struct proc and kernel stack (address space and descriptors are
 * released at exit) so its parent can collect the exit status. Kernel threads, and children
 * of a parent that ignores SIGCHLD, become DEAD instead and are freed by the scheduler right
 * after they switch away for the last time (sched_finish_switch).
 *
 * Threads (thread.c): a process may have several struct procs, one per thread. Everything
 * here that is about the PROCESS (wait, the parent, the exit status, orphans, the process
 * list) uses the group leader `p->leader`; the other threads are invisible to wait. A
 * thread that ends while others run (exit, not exit_group) becomes DEAD at once, or a
 * ZOMBIE if it is the leader, which stays as the process's anchor until the last thread
 * ends; the last thread does the process's exit below. */
#include <kernel/fdtable.h>
#include <kernel/io.h>
#include <kernel/kerrno.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/proc_internal.h>
void labs_cmdline_init(const char *cmdline);   /* kernel/labs/labs_cmdline.c */
#include <kernel/string.h>
#include <kernel/timer.h>
#include <kernel/trace.h>
#include <kernel/tty.h>
#include <kernel/uaccess.h>
#include <kernel/vfs.h>

struct proc *proc_table[NPROC];
static int next_pid = 1;
static int nuser;                   /* live user processes (incl. zombies) */
static struct proc *init_proc;

extern char boot_stack_top[];

/* ---- table ------------------------------------------------------------------------- */

struct proc *proc_by_pid(int pid) {
    if (pid <= 0) return NULL;
    for (int i = 0; i < NPROC; i++) {
        struct proc *p = proc_table[i];
        if (p && p->pid == pid && p->state != P_EMBRYO && p->state != P_DEAD) return p;
    }
    return NULL;
}

static int pid_in_use(int pid) {
    for (int i = 0; i < NPROC; i++) {
        struct proc *p = proc_table[i];
        if (p && (p->pid == pid || p->pgid == pid || p->sid == pid)) return 1;
    }
    return 0;
}

int proc_user_count(void) { return nuser; }

/* A vfork child (clone CLONE_VM|CLONE_VFORK) has called exec or is exiting: it no longer
 * uses its parent's memory, so the parent, asleep in clone, may continue. */
void proc_vfork_release(struct proc *p) {
    struct proc *par = p->vfork_parent;
    if (!par) return;
    p->vfork_parent = NULL;
    par->vfork_done = 1;
    wq_wake_all(&par->vfork_wq);
}

/* exec by a thread of PID 1 that was not its leader (thread.c): the new leader is init. */
void proc_replace_init(struct proc *old, struct proc *new_) {
    if (init_proc == old) init_proc = new_;
}

struct proc *proc_alloc(int kthread) {
    if (!kthread && nuser >= NPROC_USER) return NULL;
    int slot = -1;
    for (int i = 1; i < NPROC; i++) if (!proc_table[i]) { slot = i; break; }
    if (slot < 0) return NULL;
    struct proc *p = kzalloc(sizeof *p);
    if (!p) return NULL;
    p->kstack_top = kstack_alloc(slot);
    if (!p->kstack_top) { kfree(p); return NULL; }
    /* PIDs grow monotonically and wrap at 32768, skipping ones still in use (also as a
     * process group or session id, like Linux). */
    do {
        p->pid = next_pid++;
        if (next_pid >= 32768) next_pid = 2;
    } while (pid_in_use(p->pid));
    p->slot = slot;
    p->state = P_EMBRYO;
    p->kthread = kthread;
    p->tgid = p->pid;               /* a new process: one thread, its own leader */
    p->leader = p;
    p->nthreads = 1;
    p->start_ms = timer_ticks() * 1000 / TIMER_HZ;
    for (int i = 0; i < NRLIMIT; i++) p->rlim[i].cur = p->rlim[i].max = ~0ULL;
    p->rlim[3].cur = USER_STACK_MAX;                 /* RLIMIT_STACK */
    p->rlim[6].cur = p->rlim[6].max = NPROC_USER;    /* RLIMIT_NPROC */
    p->rlim[7].cur = p->rlim[7].max = VFS_FD_MAX;    /* RLIMIT_NOFILE */
    if (!kthread) nuser++;
    proc_table[slot] = p;           /* published last: interrupt handlers skip EMBRYO */
    return p;
}

void proc_free(struct proc *p) {
    uint64_t f = irq_save();
    proc_table[p->slot] = NULL;
    irq_restore(f);
    if (!p->kthread) nuser--;
    if (p->as && --p->as->users == 0) as_destroy(p->as);
    kstack_free(p->slot);
    kfree(p);
}

/* The first switch_context into p "returns" into user_entry_trampoline with RSP at its
 * interrupt frame, which ret_to_user then restores with IRETQ. */
void proc_set_user_entry(struct proc *p) {
    uint64_t *sp = (uint64_t *)proc_uframe(p);
    *--sp = (uint64_t)user_entry_trampoline;
    for (int i = 0; i < 6; i++) *--sp = 0;     /* r15 r14 r13 r12 rbx rbp */
    p->ctx_rsp = (uint64_t)sp;
}

/* ---- accessors (proc.h) ------------------------------------------------------------- */

struct proc *proc_current(void) { return cur_proc; }
/* The id of the thread: what the scheduler, the trace and lockwatch call it. */
int proc_pid(const struct proc *p) { return p ? p->pid : 0; }
int proc_tgid(const struct proc *p) { return p ? p->tgid : 0; }
int proc_pgid(const struct proc *p) { return p ? p->pgid : 0; }
int proc_sid(const struct proc *p) { return p ? p->sid : 0; }
const char *proc_name(const struct proc *p) { return p ? p->name : "kernel"; }
const struct cred *proc_cred(const struct proc *p) {
    static const struct cred root;
    return p ? &p->cred : &root;
}
void *proc_io_state(struct proc *p) { return p ? p->io : NULL; }

/* ---- fork --------------------------------------------------------------------------- */

/* fork from a thread copies only the calling thread (POSIX): the child is a new process
 * with one thread, whose registers are the caller's, in a copy-on-write copy of the whole
 * address space (the other threads' stacks and any locks they held included). Its parent
 * is the caller's PROCESS (the group leader), so any thread may wait for it. */
long do_fork(void) { return fork_common(0, NULL); }

/* share_vm (clone with CLONE_VM|CLONE_VFORK, thread.c): the child uses the parent's address
 * space itself, not a copy, until it calls exec or exits. *out = the new child. */
long fork_common(int share_vm, struct proc **out) {
    struct proc *parent = cur_proc;
    if (!parent || parent->kthread) return -EINVAL;
    struct proc *c = proc_alloc(0);
    if (!c) return -EAGAIN;
    if (share_vm) {
        c->as = parent->as;
        c->as->users++;
    } else {
        c->as = as_clone(parent->as);
        if (!c->as) { c->state = P_DEAD; proc_free(c); return -ENOMEM; }
        if (__builtin_expect(trace_on, 0)) trace_vm_fork(parent, c);  /* pagewatch: COW */
    }
    c->io = io_proc_fork(parent->io);
    if (!c->io && parent->io) { c->state = P_DEAD; proc_free(c); return -ENOMEM; }

    memcpy(c->name, parent->name, sizeof c->name);
    c->cred = parent->cred;
    c->parent = parent->leader;
    c->ppid = parent->tgid;
    c->pgid = parent->pgid;
    c->sid = parent->sid;
    c->fs_base = parent->fs_base;
    c->gs_base = parent->gs_base;
    c->sig_blocked = parent->sig_blocked;          /* pending signals are NOT inherited */
    memcpy(c->sigact, parent->sigact, sizeof c->sigact);
    memcpy(c->rlim, parent->rlim, sizeof c->rlim);
    watch_fork(parent, c);          /* grading support: watch session, lab switches */
    if (__builtin_expect(trace_on, 0)) trace_fork(parent->leader, c);  /* strace -f: the process */
    fpu_save(c->fpu);   /* the LIVE registers are the parent's (parent->fpu is stale) */

    /* The child resumes in user mode at the same place as the parent, with RAX = 0. */
    *proc_uframe(c) = *proc_uframe(parent);
    proc_uframe(c)->rax = 0;
    proc_set_user_entry(c);
    int pid = c->pid;
    if (out) *out = c;
    else sched_make_runnable(c);
    return pid;
}

long sys_fork(long a, long b, long c, long d, long e, long f) {
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
    return do_fork();
}

/* vfork is implemented as fork (copy-on-write makes it cheap enough); the parent does not
 * wait for the child's exec. Programs that use vfork correctly cannot tell. */
long sys_vfork(long a, long b, long c, long d, long e, long f) {
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
    return do_fork();
}

/* ---- exit ----------------------------------------------------------------------------- */

/* The process ends (exit_group, a fatal signal, a failed signal frame ...): every thread of
 * it ends, and `status` is what the parent's wait sees. With other threads alive, the first
 * caller records the status and sends them SIGKILL; each of them ends at its next return
 * towards user mode (an interruptible sleep is cut short), and the last one to go does the
 * process's exit (thread_exit). The caller ends right away. */
void do_exit(int status) {
    struct proc *p = cur_proc, *L = p->leader;
    if (L->nthreads > 1) {
        uint64_t f = irq_save();
        if (!L->group_exit) {
            L->group_exit = GROUP_EXITING;
            L->group_status = status;
            thread_kill_others(p);
        }
        irq_restore(f);
    }
    thread_exit(status);
}

/* CLONE_CHILD_CLEARTID (set_tid_address): the C library's pthread_join sleeps on the
 * thread's id word; the kernel writes 0 there and wakes one waiter when the thread ends
 * (Linux mm_release). A bad pointer is ignored, as on Linux. */
static void clear_child_tid(struct proc *p) {
    uint64_t a = p->clear_child_tid;
    p->clear_child_tid = 0;
    if (!a || !p->as || p->leader->nthreads < 2) return;   /* nobody left to tell */
    uint32_t zero = 0;
    if (copy_to_user((void *)a, &zero, sizeof zero) == 0) futex_wake_addr(p->as, a, 1);
}

/* One thread ends (exit(2), or a thread of a process that is ending). */
void thread_exit(int status) {
    struct proc *p = cur_proc, *L = p->leader;
    irq_enable();
    proc_vfork_release(p);          /* a vfork child: its parent may go on */
    if (L == init_proc && L->nthreads == 1) {
        kprintf("proc: init (pid 1) exited with status 0x%x; shutting down\n", status);
        if (vfs_root_mounted() && vfs_umount("/") < 0) vfs_sync();
        machine_power_off();
    }
    clear_child_tid(p);
    int last = --L->nthreads == 0;  /* no lock: kernel code is not preempted (proc.h) */
    if (!last) {
        /* The process lives on. A thread gives back its references; the leader keeps them
         * (and its struct proc, as a ZOMBIE) as the process's anchor for wait, kill and ps
         * until the last thread has gone. */
        if (__builtin_expect(trace_on, 0)) {                               /* kernel/trace */
            trace_thread_exit(p, status);
            trace_thread_gone(p);   /* a session this thread started ends with it */
        }
        p->exit_status = status;
        if (p != L) {
            L->dead_uticks += p->uticks;
            L->dead_sticks += p->sticks;
            L->dead_ticks += p->cpu_ticks;
            io_proc_exit(p->io);
            p->io = NULL;
            as_put(p, p->as, TRACE_VM_REL_EXIT);
            p->as = NULL;
        }
        irq_disable();
        p->state = p == L ? P_ZOMBIE : P_DEAD;  /* DEAD: freed by the next process to run */
        wq_wake_all(&L->thread_wq); /* an exec waiting for the others to end */
        sched_block_exit();
    }

    /* The last thread: the process exits. */
    if (L->group_exit == GROUP_EXITING) status = L->group_status;
    L->group_exit = 0;
    watch_exit(L);                  /* grading support (watch.c): the process's counts */
    if (__builtin_expect(trace_on, 0)) trace_exit(L, status);     /* kernel/trace */
    if (__builtin_expect(trace_on, 0) && p != L) trace_thread_gone(p);
    if (p != L) {                   /* the leader's references, kept until now */
        io_proc_exit(L->io);
        L->io = NULL;
        as_put(L, L->as, TRACE_VM_REL_EXIT);
        L->as = NULL;
        L->dead_uticks += p->uticks;
        L->dead_sticks += p->sticks;
        L->dead_ticks += p->cpu_ticks;
    }
    io_proc_exit(p->io);
    p->io = NULL;
    /* as_destroy switches CR3 to the kernel tables first; traced, it also counts. */
    as_put(p, p->as, TRACE_VM_REL_EXIT);
    p->as = NULL;

    uint64_t fl = irq_save();
    /* Orphans are adopted by init, which reaps them. (Threads carry a copy of their
     * process's parent, so every thread of an orphaned process is updated.) */
    int zombie_orphans = 0;
    for (int i = 0; i < NPROC; i++) {
        struct proc *q = proc_table[i];
        if (!q || q->parent != L) continue;
        if (__builtin_expect(trace_on, 0) && q == q->leader) trace_proc_orphan(q, L);
        q->parent = init_proc;
        q->ppid = init_proc ? init_proc->pid : 0;
        if (q->state == P_ZOMBIE && q == q->leader && !q->nthreads) zombie_orphans = 1;
    }
    if (zombie_orphans && init_proc) wq_wake_all(&init_proc->child_wq);

    L->exit_status = status;
    struct proc *parent = L->parent;
    int autoreap = parent && (parent->sigact[SIGCHLD].handler == SIG_IGN ||
                              (parent->sigact[SIGCHLD].flags & 0x2 /* SA_NOCLDWAIT */));
    if (p == L) {
        p->state = autoreap ? P_DEAD : P_ZOMBIE;   /* DEAD: POSIX, nobody will wait */
    } else {
        p->state = P_DEAD;          /* the leader is already a ZOMBIE, not running */
        if (autoreap) { L->state = P_DEAD; proc_free(L); L = NULL; }
    }
    if (parent) {
        sig_post(parent, SIGCHLD, L ? L->pid : p->tgid);
        wq_wake_all(&parent->child_wq);
    }
    (void)fl;
    irq_disable();
    sched_block_exit();
}

/* exit(2) ends the calling THREAD only (Linux); the C library's exit() calls exit_group.
 * In a single-threaded process the two are the same. */
long sys_exit(long code, long b, long c, long d, long e, long f) {
    (void)b; (void)c; (void)d; (void)e; (void)f;
    thread_exit((int)((code & 0xff) << 8));
}

long sys_exit_group(long code, long b, long c, long d, long e, long f) {
    (void)b; (void)c; (void)d; (void)e; (void)f;
    do_exit((int)((code & 0xff) << 8));
}

/* ---- wait4 ---------------------------------------------------------------------------- */

#define WNOHANG 1

static int wait_match(struct proc *c, int pid, struct proc *self) {
    if (pid > 0) return c->pid == pid;
    if (pid == -1) return 1;
    if (pid == 0) return c->pgid == self->pgid;
    return c->pgid == -pid;
}

/* wait4 is a PROCESS's call: any thread may collect the process's children, which are
 * group leaders whose parent is our leader; a child counts as exited when its last thread
 * has (a leader that is a ZOMBIE while its other threads run is not ready yet).
 * A signal that ends the sleep does not end the call at once: the children are looked at
 * again first, as on Linux, because the signal is often the SIGCHLD of the very child we
 * wait for. A child that is ready is returned, no children left (it was reaped by
 * SA_NOCLDWAIT) is -ECHILD, and only otherwise is the result -EINTR. The signal stays
 * pending in every case, so its handler runs on the way back to user mode. */
long sys_wait4(long pid_, long ustatus, long options, long urusage, long e, long f) {
    (void)e; (void)f;
    struct proc *self = cur_proc->leader;
    int pid = (int)pid_;
    if (options & ~(WNOHANG | 2 | 4 | 8 | 0x01000000 | 0x20000000 | 0x40000000 | 0x80000000L))
        return -EINVAL;
    if (pid == -2147483647 - 1) return -ESRCH;
    int interrupted = 0;
    for (;;) {
        int have = 0;
        struct proc *z = NULL;
        for (int i = 0; i < NPROC; i++) {
            struct proc *c = proc_table[i];
            if (!c || c->parent != self || c != c->leader || c->state == P_EMBRYO ||
                c->state == P_DEAD) continue;
            if (!wait_match(c, pid, self)) continue;
            have = 1;
            if (c->state == P_ZOMBIE && !c->nthreads) { z = c; break; }
        }
        if (z) {
            int st = z->exit_status;
            if (ustatus && copy_to_user((void *)ustatus, &st, sizeof st) < 0) return -EFAULT;
            /* struct rusage (144 bytes): ru_utime and ru_stime (struct timeval) of the child
             * and of the children it waited for (kernel/proc/acct.c); the rest is zero. */
            uint64_t cu = z->uticks + z->dead_uticks + z->cuticks;
            uint64_t cs = z->sticks + z->dead_sticks + z->csticks;
            if (urusage) {
                int64_t ru[18];
                memset(ru, 0, sizeof ru);
                ru[0] = (int64_t)(cu / TIMER_HZ);
                ru[1] = (int64_t)(cu % TIMER_HZ * (1000000 / TIMER_HZ));
                ru[2] = (int64_t)(cs / TIMER_HZ);
                ru[3] = (int64_t)(cs % TIMER_HZ * (1000000 / TIMER_HZ));
                if (copy_to_user((void *)urusage, ru, sizeof ru) < 0) return -EFAULT;
            }
            int zpid = z->pid;
            if (__builtin_expect(trace_on, 0)) trace_proc_reap(self, z);  /* kernel/trace */
            self->cuticks += cu;
            self->csticks += cs;
            proc_free(z);
            return zpid;
        }
        if (!have) return -ECHILD;
        if (options & WNOHANG) return 0;
        if (interrupted) return -EINTR;
        uint64_t fl = irq_save();
        interrupted = wq_sleep(&self->child_wq, 1) == -EINTR;
        irq_restore(fl);
    }
}

/* ---- identifiers ---------------------------------------------------------------------- */

#define NOARGS (void)a; (void)b; (void)c; (void)d; (void)e; (void)f
/* getpid is the process's id (the same in every thread), gettid the thread's own. */
long sys_getpid(long a, long b, long c, long d, long e, long f) { NOARGS; return cur_proc->tgid; }
long sys_gettid(long a, long b, long c, long d, long e, long f) { NOARGS; return cur_proc->pid; }
long sys_getppid(long a, long b, long c, long d, long e, long f) {
    NOARGS;
    return cur_proc->parent ? cur_proc->parent->pid : 0;
}
long sys_getpgrp(long a, long b, long c, long d, long e, long f) { NOARGS; return cur_proc->pgid; }

long sys_getpgid(long a, long b, long c, long d, long e, long f) {
    (void)b; (void)c; (void)d; (void)e; (void)f;
    struct proc *p = a ? proc_by_pid((int)a) : cur_proc;
    return p ? p->pgid : -ESRCH;
}

long sys_getsid(long a, long b, long c, long d, long e, long f) {
    (void)b; (void)c; (void)d; (void)e; (void)f;
    struct proc *p = a ? proc_by_pid((int)a) : cur_proc;
    return p ? p->sid : -ESRCH;
}

/* setpgid(pid, pgid) with the POSIX rules: only yourself or a child that has not exec'd
 * (we do not track exec, so any child), in the same session, and not a session leader;
 * the target group must exist in the same session (or be the process's own pid). */
long sys_setpgid(long a, long b, long c, long d, long e, long f) {
    (void)c; (void)d; (void)e; (void)f;
    int pid = (int)a, pgid = (int)b;
    struct proc *self = cur_proc;
    if (pgid < 0) return -EINVAL;
    struct proc *p = pid ? proc_by_pid(pid) : self;
    if (p) p = p->leader;               /* a thread id names its process */
    if (!p || (p != self->leader && p->parent != self->leader)) return -ESRCH;
    if (p->sid != self->sid) return -EPERM;
    if (p->pid == p->sid) return -EPERM;            /* session leader */
    if (!pgid) pgid = p->pid;
    if (pgid != p->pid) {
        int ok = 0;
        for (int i = 0; i < NPROC; i++) {
            struct proc *q = proc_table[i];
            if (q && q->state != P_EMBRYO && q->state != P_DEAD && q->pgid == pgid && q->sid == self->sid) ok = 1;
        }
        if (!ok) return -EPERM;
    }
    p->pgid = pgid;
    thread_group_sync(p, SYNC_PGRP);
    return 0;
}

long sys_setsid(long a, long b, long c, long d, long e, long f) {
    NOARGS;
    struct proc *self = cur_proc;
    for (int i = 0; i < NPROC; i++) {
        struct proc *q = proc_table[i];
        if (q && q->state != P_DEAD && q->pgid == self->tgid) return -EPERM; /* already a group leader */
    }
    self->sid = self->pgid = self->tgid;
    thread_group_sync(self, SYNC_PGRP);
    return self->sid;
}

/* Credentials (getuid ... setgroups) live in cred.c (milestone 4). */

long sys_set_tid_address(long a, long b, long c, long d, long e, long f) {
    (void)b; (void)c; (void)d; (void)e; (void)f;
    cur_proc->clear_child_tid = (uint64_t)a;   /* written 0 + futex wake at thread exit */
    return cur_proc->pid;
}

/* ---- k36_procinfo --------------------------------------------------------------------- */

long sys_k36_procinfo(long idx, long uout, long c, long d, long e, long f) {
    (void)c; (void)d; (void)e; (void)f;
    if (idx < 0) return -ESRCH;
    long n = 0;
    for (int i = 0; i < NPROC; i++) {
        struct proc *p = proc_table[i];
        if (!p || p->state == P_EMBRYO || p->state == P_DEAD || p->state == P_UNUSED) continue;
        if (p == sched_idle()) continue;             /* pid 0 is not listed, as on Linux */
        if (p != p->leader) continue;                /* one entry per process, not per thread
                                                      * (threads: K36_KINFO_THREADS, ps -L) */
        if (n++ != idx) continue;
        struct k36_procinfo pi;
        memset(&pi, 0, sizeof pi);
        uint64_t ticks, ut, st;
        thread_group_times(p, &ticks, &ut, &st);
        int intr;
        pi.pid = p->pid;
        pi.ppid = p->parent ? p->parent->pid : 0;
        pi.pgid = p->pgid;
        pi.sid = p->sid;
        pi.uid = p->cred.uid;
        pi.state = (uint32_t)thread_group_state(p, &intr);
        pi.vm_bytes = p->as ? vm_bytes(p->as) : 0;
        pi.rss_bytes = p->as ? p->as->rss_pages * PAGE_SIZE : 0;
        pi.cpu_ms = ticks * 1000 / TIMER_HZ;
        pi.start_ms = p->start_ms;
        pi.priority = sched_current_policy()->priority(p);
        pi.tty = p->kthread ? 0 : io_proc_tty(p->io);   /* 1 = tty1 (console), 2 = tty2 ... */
        memcpy(pi.name, p->name, sizeof pi.name);
        return copy_to_user((void *)uout, &pi, sizeof pi) < 0 ? -EFAULT : 0;
    }
    return -ESRCH;
}

/* ---- PID 1 ---------------------------------------------------------------------------- */

/* Value of "key=" in the kernel command line, copied into out. */
static int cmdline_get(const char *cmdline, const char *key, char *out, size_t cap) {
    size_t kl = strlen(key);
    const char *s = cmdline;
    while (s && *s) {
        while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
        const char *tok = s;
        while (*s && *s != ' ' && *s != '\t' && *s != '\n' && *s != '\r') s++;
        if ((size_t)(s - tok) > kl && !strncmp(tok, key, kl) && tok[kl] == '=') {
            size_t n = (size_t)(s - tok) - kl - 1;
            if (n >= cap) n = cap - 1;
            memcpy(out, tok + kl + 1, n);
            out[n] = 0;
            return 1;
        }
    }
    return 0;
}

static int start_init(const char *path) {
    struct proc *p = proc_alloc(0);
    if (!p) return -ENOMEM;
    p->pgid = p->sid = p->pid;
    p->io = io_proc_create_init();
    struct exec_args a = { 0 };
    static const char *const env[] = { "HOME=/", "PATH=/bin:/sbin:/usr/bin", "TERM=vt100" };
    int r = exec_args_add(&a, path, strlen(path));
    for (unsigned i = 0; r == 0 && i < 3; i++) r = exec_args_add(&a, env[i], strlen(env[i]));
    if (r == 0) { a.argc = 1; a.envc = 3; r = exec_image(p, path, &a); }
    kfree(a.buf);
    if (r < 0) {
        io_proc_exit(p->io);
        p->io = NULL;
        p->state = P_DEAD;
        proc_free(p);
        next_pid = 1;
        return r;
    }
    init_proc = p;
    proc_set_user_entry(p);
    sched_make_runnable(p);
    return 0;
}

void userspace_start(const struct boot_info *bi) {
    const char *cmdline = bi && bi->cmdline ? bi->cmdline : "";
    char init_path[128] = "", policy[16] = "", ptest[16] = "";
    cmdline_get(cmdline, "init", init_path, sizeof init_path);
    cmdline_get(cmdline, "sched", policy, sizeof policy);
    cmdline_get(cmdline, "proctest", ptest, sizeof ptest);
    labs_cmdline_init(cmdline);   /* labs 5-6 switches: pagefault=lab, pipebuf=lab */

    vm_init();
    arch_user_init();
    sched_init(policy);

    const char *candidates[4];
    int n = 0;
    if (init_path[0]) candidates[n++] = init_path;
    candidates[n++] = "/sbin/init";
    candidates[n++] = "/bin/init";
    candidates[n++] = "/bin/sh";
    const char *started = NULL;
    for (int i = 0; i < n && !started; i++) {
        int r = start_init(candidates[i]);
        if (r == 0) started = candidates[i];
        else kprintf("proc: cannot start init '%s': %s\n", candidates[i], vfs_strerror(r));
    }
    if (!started) {
        kprintf("proc: no init program could be started; falling back to the kernel shell\n");
        return;
    }
    kprintf("proc: starting init '%s' as pid %d (scheduler %s)\n", started, init_proc->pid,
            sched_current_policy()->name);

    if (!strcmp(ptest, "kthread")) proc_selftest_start();   /* kernel/sched/selftest.c */

    /* The boot thread becomes the idle thread (pid 0) and never returns. */
    struct proc *idle = kzalloc(sizeof *idle);
    if (!idle) panic("proc: no memory for the idle thread");
    strlcpy(idle->name, "idle", sizeof idle->name);
    idle->kthread = 1;
    idle->state = P_RUNNABLE;
    idle->kstack_top = (uint64_t)boot_stack_top;
    idle->slot = 0;
    fpu_init_state(idle->fpu);
    proc_table[0] = idle;
    cpu_set_kernel_stack(idle->kstack_top);
    sched_start(idle);
}
