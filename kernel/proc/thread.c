/* Threads: clone(CLONE_THREAD), futexes, and the bookkeeping of a thread group.
 *
 * DESIGN (docs/process.md, "Threads"). A thread is a struct proc of its own. That is the
 * whole trick: the scheduler, its policies (kernel/sched/policy_*.c), the wait queues,
 * sleeping, waking, time slices and CPU accounting already work on struct procs, so they
 * schedule threads without knowing it, and the lab 4 policies need no change. What makes
 * several struct procs one PROCESS:
 *  - they have the same `tgid` (thread group id = the process id that getpid returns) and
 *    the same `leader` (the struct proc whose pid is the tgid);
 *  - they point to the SAME address space and the SAME I/O state (descriptor table, cwd,
 *    umask), each holding a reference (addr_space.users, io_ctx.users): the last thread to
 *    go frees them;
 *  - the rest of what a process owns (credentials, signal handlers, resource limits,
 *    process group and session, parent, name) is COPIED into every thread, and the few
 *    system calls that change it copy the change to all threads (thread_group_sync). With
 *    one CPU and no kernel preemption the copies are never seen half-updated.
 * Each thread has its own registers (its interrupt frame and kernel stack), FPU state,
 * fs_base (the thread pointer: thread-local storage, errno), signal mask, pending signals
 * and CPU times.
 *
 * The process is the leader's struct proc for everybody outside: wait4 waits for leaders,
 * kill(pid) finds the leader, ps lists leaders. If the leader's own thread ends first
 * (pthread_exit in main), it stays as a ZOMBIE that only its last thread will release.
 *
 * Concurrency: everything here follows the kernel's model (<kernel/proc.h>): one CPU,
 * kernel code is not preempted, so the thread-group fields need no lock; those that a
 * signal from an interrupt handler may read are changed with interrupts off. */
#define K36_TRACE_KERNEL
#include "../../user/include/k36_trace.h"
#include <kernel/fdtable.h>
#include <kernel/io.h>
#include <kernel/kerrno.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/proc_internal.h>
#include <kernel/string.h>
#include <kernel/timer.h>
#include <kernel/trace.h>
#include <kernel/uaccess.h>
#include <kernel/vfs.h>

/* ---- the thread group ------------------------------------------------------------------ */

/* Drop p's reference on an address space; the last one frees it (through the trace when
 * a session is on, so pagewatch sees what was freed). */
void as_put(struct proc *p, struct addr_space *as, int why) {
    if (!as || --as->users > 0) return;
    if (__builtin_expect(trace_on, 0)) trace_vm_release(p, as, why);
    else as_destroy(as);
}

/* Copy the process-wide state named by `what` (SYNC_*) from p to the other threads of its
 * process (the exited leader included: it is what kill and ps look at). */
void thread_group_sync(struct proc *p, unsigned what) {
    struct proc *t;
    if (p->leader->nthreads <= 1 && p == p->leader) return;   /* single-threaded */
    uint64_t f = irq_save();
    for_each_thread(p, t) {
        if (t == p) continue;
        if (what & SYNC_CRED) t->cred = p->cred;
        if (what & SYNC_SIGACT) memcpy(t->sigact, p->sigact, sizeof t->sigact);
        if (what & SYNC_RLIM) memcpy(t->rlim, p->rlim, sizeof t->rlim);
        if (what & SYNC_PGRP) { t->pgid = p->pgid; t->sid = p->sid; }
        if (what & SYNC_NAME) memcpy(t->name, p->name, sizeof t->name);
    }
    irq_restore(f);
}

/* exit_group, a fatal signal, exec: every other thread that has not exited gets SIGKILL,
 * which cannot be blocked or caught. A thread asleep interruptibly is woken at once; one
 * in user mode or about to return there dies on its way back (user_return_work). */
void thread_kill_others(struct proc *p) {
    struct proc *t;
    for_each_thread(p, t)
        if (t != p && thread_alive(t)) sig_post_thread(t, SIGKILL, 0);
}

/* CPU time of a whole process: its live threads plus the ones that have ended. */
void thread_group_times(const struct proc *p, uint64_t *ticks, uint64_t *u, uint64_t *s) {
    const struct proc *L = p->leader;
    struct proc *t;
    uint64_t f = irq_save();
    *ticks = L->dead_ticks;
    *u = L->dead_uticks;
    *s = L->dead_sticks;
    if (L->kthread) { *ticks += L->cpu_ticks; *u += L->uticks; *s += L->sticks; }
    else for_each_thread(L, t) { *ticks += t->cpu_ticks; *u += t->uticks; *s += t->sticks; }
    irq_restore(f);
}

/* The state of a whole process for ps/top: 'Z' once every thread has ended, else 'R' if
 * any thread is runnable, else 'S' (*intr = 1 if one sleeps interruptibly; all asleep
 * uninterruptibly is what PROCSTAT calls 'D'). */
char thread_group_state(const struct proc *p, int *intr) {
    const struct proc *L = p->leader;
    struct proc *t;
    *intr = 0;
    if (L->state == P_ZOMBIE && !L->nthreads) return 'Z';
    if (L->kthread) {
        *intr = L->sleep_intr == 1;
        return L->state == P_RUNNABLE ? 'R' : 'S';
    }
    char st = 'S';
    for_each_thread(L, t) {
        if (t->state == P_RUNNABLE) st = 'R';
        else if (t->state == P_SLEEPING && t->sleep_intr == 1) *intr = 1;
    }
    return st;
}

/* execve in a process with several threads (POSIX): the other threads end, and the caller
 * continues alone, as the process: if it was not the leader it takes over the leader's
 * pid, parent and children, and the old leader's struct proc is freed (Linux de_thread).
 * Called by exec_commit after the new image is complete (nothing can fail any more) and
 * before the old address space is released (the dying threads may still touch it). The
 * wait is uninterruptible but short: every other thread got SIGKILL and ends at its next
 * return towards user mode. */
void thread_exec_takeover(struct proc *p) {
    struct proc *L = p->leader;
    if (L->nthreads <= 1 && p == L) return;          /* the common case: one thread */
    uint64_t f = irq_save();
    L->group_exit = GROUP_EXEC;
    thread_kill_others(p);
    while (L->nthreads > 1) wq_sleep(&L->thread_wq, 0);
    L->group_exit = 0;
    if (p != L) {
        /* L's thread has ended (it is a ZOMBIE) but L still holds the process's references
         * and identity. Move them to p. */
        p->pid = L->pid;                             /* tgid is unchanged */
        p->leader = p;
        p->nthreads = 1;
        p->parent = L->parent;
        p->ppid = L->ppid;
        p->start_ms = L->start_ms;
        p->cuticks = L->cuticks;
        p->csticks = L->csticks;
        p->dead_uticks = L->dead_uticks + L->uticks;
        p->dead_sticks = L->dead_sticks + L->sticks;
        p->dead_ticks = L->dead_ticks + L->cpu_ticks;
        memcpy(p->watch_calls, L->watch_calls, sizeof p->watch_calls);
        for (int i = 0; i < NPROC; i++) {
            struct proc *q = proc_table[i];
            if (q && q->parent == L) q->parent = p;  /* the children follow */
        }
        proc_replace_init(L, p);
        irq_restore(f);
        io_proc_exit(L->io);                         /* p holds its own references */
        L->io = NULL;
        as_put(L, L->as, TRACE_VM_REL_EXEC);
        L->as = NULL;
        f = irq_save();
        L->state = P_DEAD;
        proc_free(L);                                /* not running: free it now */
    }
    irq_restore(f);
}

/* ---- clone ------------------------------------------------------------------------------- */

#define CSIGNAL              0x000000ffUL
#define CLONE_VM             0x00000100UL
#define CLONE_FS             0x00000200UL
#define CLONE_FILES          0x00000400UL
#define CLONE_SIGHAND        0x00000800UL
#define CLONE_THREAD         0x00010000UL
#define CLONE_SYSVSEM        0x00040000UL
#define CLONE_SETTLS         0x00080000UL
#define CLONE_PARENT_SETTID  0x00100000UL
#define CLONE_CHILD_CLEARTID 0x00200000UL
#define CLONE_DETACHED       0x00400000UL   /* ignored by Linux too */
#define CLONE_CHILD_SETTID   0x01000000UL

/* What a pthread library passes (musl and ours); CLONE_SYSVSEM, the tid pointers and TLS are
 * optional. A thread must share memory, descriptors, cwd and handlers with its process. */
#define THREAD_NEED  (CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD)
#define THREAD_ALLOW (THREAD_NEED | CLONE_SYSVSEM | CLONE_SETTLS | CLONE_PARENT_SETTID | \
                      CLONE_CHILD_CLEARTID | CLONE_CHILD_SETTID | CLONE_DETACHED | CSIGNAL)
#define CLONE_VFORK          0x00004000UL
/* Without CLONE_THREAD: a plain fork (what glibc's fork passes), or a real vfork, with
 * CLONE_VM|CLONE_VFORK (musl's posix_spawn and system): the child runs in the parent's
 * own memory (on the stack it was given) and the parent sleeps until the child has
 * called exec or exited. CLONE_VM alone (a process sharing memory for good) is refused. */
#define FORK_ALLOW   (CSIGNAL | CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID | CLONE_CHILD_SETTID | \
                      CLONE_VM | CLONE_VFORK)

static long clone_process(unsigned long flags, uint64_t newsp, uint64_t ptid, uint64_t ctid) {
    if (flags & ~FORK_ALLOW) return -EINVAL;
    if ((flags & CSIGNAL) != SIGCHLD && (flags & CSIGNAL) != 0) return -EINVAL;
    if ((flags & CLONE_VM) && !(flags & CLONE_VFORK)) return -EINVAL;
    if (newsp >= USER_TOP) return -EINVAL;
    struct proc *c, *me = cur_proc;
    long pid = fork_common((flags & CLONE_VM) != 0, &c);
    if (pid < 0) return pid;
    int32_t v = (int32_t)pid;
    if (newsp) proc_uframe(c)->rsp = newsp;
    if (flags & CLONE_PARENT_SETTID) (void)copy_to_user((void *)ptid, &v, sizeof v);
    if (flags & CLONE_CHILD_SETTID) (void)vm_write(c->as, ctid, &v, sizeof v);
    if (flags & CLONE_CHILD_CLEARTID) c->clear_child_tid = ctid;
    if (!(flags & CLONE_VFORK)) {
        sched_make_runnable(c);
        return pid;
    }
    /* vfork: wait until the child has let go of our memory. The child cannot be freed
     * before it does: it calls proc_vfork_release on every path out (exec_commit,
     * thread_exit). The wait is KILLABLE, as on Linux: a signal that will end the process
     * (SIGKILL, also the one a group exit or another thread's exec sends, or an unblocked
     * signal whose action is the default "terminate": Ctrl+C, kill -TERM) ends it; other
     * signals stay pending, because a handler must not run on the stack the child is
     * using. Then the child is detached (it goes on alone, holding its own reference to
     * the memory) and this thread dies here, without returning to user mode. */
    uint64_t f = irq_save();
    me->vfork_done = 0;
    c->vfork_parent = me;
    sched_make_runnable(c);
    while (!me->vfork_done) {
        if (wq_sleep(&me->vfork_wq, WQ_KILLABLE) == -EINTR && !me->vfork_done) {
            int sig = signal_fatal_pending();
            if (!sig) continue;              /* (its action changed meanwhile) */
            c->vfork_parent = NULL;          /* c is alive: it has not released us */
            irq_restore(f);
            signal_die_now(sig);             /* never back to user mode on c's stack */
        }
    }
    irq_restore(f);
    return pid;
}

/* clone(flags, newsp, parent_tid, child_tid, tls): Linux x86-64 argument order. With
 * CLONE_THREAD: a new thread of the caller's process, starting where the caller returns
 * from clone, with RAX = 0, RSP = newsp and (CLONE_SETTLS) FS base = tls. The C library's
 * clone wrapper makes the new thread call the start function on its new stack. */
long sys_clone(long a, long b, long c, long d, long e, long f_) {
    (void)f_;
    unsigned long flags = (unsigned long)a;
    uint64_t newsp = (uint64_t)b, ptid = (uint64_t)c, ctid = (uint64_t)d, tls = (uint64_t)e;
    struct proc *parent = cur_proc, *L = parent->leader;
    if (!(flags & CLONE_THREAD)) return clone_process(flags, newsp, ptid, ctid);
    if ((flags & THREAD_NEED) != THREAD_NEED || (flags & ~THREAD_ALLOW)) return -EINVAL;
    if (newsp >= USER_TOP || ((flags & CLONE_SETTLS) && tls >= USER_TOP)) return -EINVAL;
    if (L->group_exit) return -EAGAIN;              /* the process is ending or exec'ing */
    struct proc *t = proc_alloc(0);
    if (!t) return -EAGAIN;
    t->tgid = parent->tgid;
    t->leader = L;
    t->nthreads = 0;                                /* counted in the leader only */
    t->as = parent->as;
    t->as->users++;
    t->io = io_proc_share(parent->io);
    memcpy(t->name, parent->name, sizeof t->name);
    t->cred = parent->cred;
    t->parent = parent->parent;
    t->ppid = parent->ppid;
    t->pgid = parent->pgid;
    t->sid = parent->sid;
    t->fs_base = (flags & CLONE_SETTLS) ? tls : parent->fs_base;
    t->gs_base = parent->gs_base;
    t->sig_blocked = parent->sig_blocked;           /* the mask is inherited, nothing pending */
    memcpy(t->sigact, parent->sigact, sizeof t->sigact);
    memcpy(t->rlim, parent->rlim, sizeof t->rlim);
    t->watch_session = parent->watch_session;       /* grading support: counted in L */
    t->watch_parent = parent->watch_parent;
    t->labflags = parent->labflags;
    t->trace_gen = parent->trace_gen;               /* a traced process: all its threads */
    fpu_save(t->fpu);                               /* the LIVE registers are the caller's */

    struct interrupt_frame *fr = proc_uframe(t);
    *fr = *proc_uframe(parent);
    fr->rax = 0;
    if (newsp) fr->rsp = newsp;
    proc_set_user_entry(t);

    int32_t tid = t->pid;
    if (flags & CLONE_PARENT_SETTID) (void)copy_to_user((void *)ptid, &tid, sizeof tid);
    if (flags & CLONE_CHILD_SETTID) (void)copy_to_user((void *)ctid, &tid, sizeof tid);
    if (flags & CLONE_CHILD_CLEARTID) t->clear_child_tid = ctid;
    L->nthreads++;
    if (__builtin_expect(trace_on, 0)) trace_thread_create(parent, t);
    sched_make_runnable(t);
    return tid;
}

/* set_robust_list(head, len): stored for the record, never walked (robust mutexes, whose
 * owner died, are not supported; musl only uses them for robust mutexes). */
long sys_set_robust_list(long head, long len, long c, long d, long e, long f) {
    (void)c; (void)d; (void)e; (void)f;
    if (len != 24) return -EINVAL;                  /* sizeof(struct robust_list_head) */
    cur_proc->robust_list = (uint64_t)head;
    return 0;
}

/* sched_getaffinity(pid, size, mask): one CPU, so the mask has bit 0 only. Returns the
 * number of bytes written (Linux). sysconf(_SC_NPROCESSORS_ONLN) asks this. */
long sys_sched_getaffinity(long pid, long size, long umask, long d, long e, long f) {
    (void)d; (void)e; (void)f;
    if (pid && !proc_by_pid((int)pid)) return -ESRCH;
    if (size < 8 || (size & 7)) return -EINVAL;
    uint64_t m = 1;
    return copy_to_user((void *)umask, &m, sizeof m) < 0 ? -EFAULT : 8;
}

/* ---- futex ----------------------------------------------------------------------------------
 * A futex ("fast user-space mutex") is a 32-bit word in user memory that threads agree to
 * use as a lock, condition variable or semaphore. Taking a free lock is one atomic
 * instruction in user space, no system call; only a thread that must WAIT asks the
 * kernel: futex(addr, FUTEX_WAIT, val) means "put me to sleep, but only if *addr still
 * equals val" (otherwise something changed: -EAGAIN, try again), and the thread that
 * changes the word calls futex(addr, FUTEX_WAKE, n) to wake up to n sleepers.
 *
 * Why the check-then-sleep is atomic here: between reading *addr and joining the wait
 * queue, no other thread can run (kernel code is not preempted, and there is one CPU) and
 * no interrupt handler touches user memory. A multi-processor kernel needs a lock around
 * that window (Linux: the hash-bucket spinlock) to avoid the lost wake-up.
 *
 * The sleepers are kept in NBUCKET wait queues; a sleeper remembers its KEY: the address
 * space and the address for private memory (the usual case: threads of one process), or
 * the physical address for a MAP_SHARED page (processes sharing memory). The key does not
 * depend on FUTEX_PRIVATE_FLAG, so a private waiter and a shared waker always meet. */

#define FUTEX_WAIT            0
#define FUTEX_WAKE            1
#define FUTEX_REQUEUE         3
#define FUTEX_CMP_REQUEUE     4
#define FUTEX_WAIT_BITSET     9
#define FUTEX_WAKE_BITSET    10
#define FUTEX_PRIVATE_FLAG  128
#define FUTEX_CLOCK_REALTIME 256
#define FUTEX_BITSET_ANY 0xffffffffu
#define NBUCKET 64

static struct wait_queue buckets[NBUCKET];

static int futex_key(struct addr_space *as, uint64_t uaddr, uint64_t key[2]) {
    if (uaddr & 3) return -EINVAL;
    if (!as || uaddr >= USER_TOP) return -EFAULT;
    struct vma *v = vm_find(as, uaddr);
    if (v && (v->flags & VMA_SHARED)) {
        uint64_t *pte = pt_walk(as->pml4, PAGE_ALIGN_DOWN(uaddr), 0);
        if (pte && (*pte & PTE_P)) {
            key[0] = 0;
            key[1] = (*pte & PTE_ADDR) | (uaddr & (PAGE_SIZE - 1));
            return 0;
        }
    }
    key[0] = (uint64_t)(uintptr_t)as;
    key[1] = uaddr;
    return 0;
}

static struct wait_queue *bucket_of(const uint64_t key[2]) {
    uint64_t h = (key[0] >> 4) ^ (key[1] >> 2) ^ (key[1] >> 12);
    return &buckets[h % NBUCKET];
}

static int same_key(const struct proc *q, const uint64_t key[2]) {
    return q->futex_key[0] == key[0] && q->futex_key[1] == key[1];
}

static unsigned count_waiters(const struct wait_queue *wq, const uint64_t key[2]) {
    unsigned n = 0;
    for (const struct proc *q = wq->head; q; q = q->wq_next) if (same_key(q, key)) n++;
    return n;
}

/* The C library may say what the word is (lockwatch prints it): our libc passes
 * K36_FUTEX_HINT(kind) in the last argument (val3) of FUTEX_WAIT and FUTEX_WAKE, which
 * Linux ignores for those two operations. Anything else (musl passes leftover registers)
 * is "unknown". */
static uint8_t hint_of(uint64_t val3) {
    if ((val3 & K36_FUTEX_HINT_MASK) != K36_FUTEX_HINT_MAGIC) return 0;
    uint64_t k = val3 & 0xff;
    return k <= K36_FUTEX_HINT_MAX ? (uint8_t)k : 0;
}

static int futex_wait(uint64_t uaddr, uint32_t val, uint64_t deadline_ns, uint32_t bitset,
                      uint8_t hint, uint64_t timeout_ns) {
    struct proc *p = cur_proc;
    uint64_t key[2];
    uint32_t cur;
    int r = futex_key(p->as, uaddr, key);
    if (r < 0) return r;
    if (copy_from_user(&cur, (const void *)uaddr, sizeof cur) < 0) return -EFAULT;
    uint64_t f = irq_save();
    if (cur != val) { irq_restore(f); return -EAGAIN; }     /* it changed: no sleep */
    struct wait_queue *wq = bucket_of(key);
    p->futex_key[0] = key[0];
    p->futex_key[1] = key[1];
    p->futex_bitset = bitset;
    p->futex_hint = hint;
    uint64_t t0 = 0;
    if (__builtin_expect(trace_on, 0)) {
        t0 = trace_futex_wait(uaddr, val, timeout_ns, hint, count_waiters(wq, key) + 1);
        trace_wait_hint(K36TR_WAIT_FUTEX, (long)uaddr);
    }
    r = sleep_until(wq, 1, deadline_ns);
    p->futex_key[0] = p->futex_key[1] = 0;
    if (__builtin_expect(trace_on, 0)) trace_futex_woke(uaddr, t0, r, hint);
    irq_restore(f);
    return r;                                   /* 0 (woken), -ETIMEDOUT or -EINTR */
}

/* Wake up to n threads asleep on key (whose bitset shares a bit with `bitset`), oldest
 * first. Returns how many were woken. IF=0 or any. */
static int wake_key(const uint64_t key[2], int n, uint32_t bitset, int *first) {
    struct wait_queue *wq = bucket_of(key);
    int woken = 0;
    uint64_t f = irq_save();
    struct proc *q = wq->head;
    while (q && woken < n) {
        struct proc *next = q->wq_next;
        if (same_key(q, key) && (q->futex_bitset & bitset)) {
            if (!woken && first) *first = q->pid;
            q->futex_key[0] = q->futex_key[1] = 0;
            wq_wake_this(wq, q);
            woken++;
        }
        q = next;
    }
    irq_restore(f);
    return woken;
}

static int futex_wake(uint64_t uaddr, int n, uint32_t bitset, uint8_t hint) {
    uint64_t key[2];
    int r = futex_key(cur_proc->as, uaddr, key);
    if (r < 0) return r;
    if (n <= 0) return 0;
    int first = 0;
    uint64_t f = irq_save();
    unsigned before = __builtin_expect(trace_on, 0) ? count_waiters(bucket_of(key), key) : 0;
    int woken = wake_key(key, n, bitset, &first);
    if (__builtin_expect(trace_on, 0)) trace_futex_wake(uaddr, woken, first, before, hint, 0);
    irq_restore(f);
    return woken;
}

/* Kernel-side wake of the CLONE_CHILD_CLEARTID word at thread exit. */
int futex_wake_addr(struct addr_space *as, uint64_t uaddr, int n) {
    uint64_t key[2];
    if (futex_key(as, uaddr, key) < 0) return 0;
    int first = 0;
    uint64_t f = irq_save();
    unsigned before = __builtin_expect(trace_on, 0) ? count_waiters(bucket_of(key), key) : 0;
    int woken = wake_key(key, n, FUTEX_BITSET_ANY, &first);
    if (__builtin_expect(trace_on, 0) && before)
        trace_futex_wake(uaddr, woken, first, before, K36_FUTEX_HINT_EXIT, 0);
    irq_restore(f);
    return woken;
}

/* FUTEX_(CMP_)REQUEUE: wake nwake sleepers of uaddr, move up to nmove of the others to
 * uaddr2 without waking them (condition variable broadcast without a thundering herd). */
static long futex_requeue(uint64_t uaddr, int nwake, int nmove, uint64_t uaddr2, int cmp,
                          uint32_t cmpval) {
    uint64_t k1[2], k2[2];
    struct proc *p = cur_proc;
    int r = futex_key(p->as, uaddr, k1);
    if (r == 0) r = futex_key(p->as, uaddr2, k2);
    if (r < 0) return r;
    if (nwake < 0 || nmove < 0) return -EINVAL;
    if (cmp) {
        uint32_t cur;
        if (copy_from_user(&cur, (const void *)uaddr, sizeof cur) < 0) return -EFAULT;
        if (cur != cmpval) return -EAGAIN;
    }
    int first = 0;
    uint64_t f = irq_save();
    struct wait_queue *wq1 = bucket_of(k1), *wq2 = bucket_of(k2);
    unsigned before = __builtin_expect(trace_on, 0) ? count_waiters(wq1, k1) : 0;
    int woken = wake_key(k1, nwake, FUTEX_BITSET_ANY, &first), moved = 0;
    struct proc *q = wq1->head;
    while (q && moved < nmove) {
        struct proc *next = q->wq_next;
        if (same_key(q, k1)) {
            q->futex_key[0] = k2[0];
            q->futex_key[1] = k2[1];
            if (wq1 != wq2) wq_move(wq1, wq2, q);
            moved++;
        }
        q = next;
    }
    if (__builtin_expect(trace_on, 0)) trace_futex_wake(uaddr, woken, first, before, 0, moved);
    irq_restore(f);
    return woken + moved;
}

struct k_timespec { int64_t sec, nsec; };

/* A timeout argument as an absolute timer_ns() deadline (0 = none). Relative for
 * FUTEX_WAIT; absolute for FUTEX_WAIT_BITSET, on CLOCK_MONOTONIC or, with
 * FUTEX_CLOCK_REALTIME, the wall clock. */
static int futex_deadline(uint64_t uts, int absolute, int realtime, uint64_t *deadline,
                          uint64_t *rel_ns) {
    *deadline = 0;
    *rel_ns = 0;
    if (!uts) return 0;
    struct k_timespec ts;
    if (copy_from_user(&ts, (const void *)uts, sizeof ts) < 0) return -EFAULT;
    if (ts.sec < 0 || ts.nsec < 0 || ts.nsec >= 1000000000LL) return -EINVAL;
    uint64_t ns = (uint64_t)ts.sec > 0x7fffffffULL ? ~0ULL / 2 : (uint64_t)ts.sec * 1000000000ULL +
                                                                (uint64_t)ts.nsec;
    uint64_t now = timer_ns();
    if (absolute) {
        uint64_t clk = realtime ? vfs_now_ns() : now;
        ns = ns > clk ? ns - clk : 0;
    }
    *rel_ns = ns;
    *deadline = now + (ns ? ns : 1);        /* 0 would mean "no timeout" to sleep_until */
    return 0;
}

/* futex(uaddr, op, val, timeout or val2, uaddr2, val3) */
long sys_futex(long a, long b, long c, long d, long e, long f) {
    uint64_t uaddr = (uint64_t)a, uaddr2 = (uint64_t)e;
    int op = (int)b, cmd = op & ~(FUTEX_PRIVATE_FLAG | FUTEX_CLOCK_REALTIME);
    uint32_t val = (uint32_t)c, val3 = (uint32_t)f;
    int realtime = (op & FUTEX_CLOCK_REALTIME) != 0;
    uint64_t deadline, rel;
    int r;
    if (realtime && cmd != FUTEX_WAIT_BITSET && cmd != FUTEX_WAIT) return -ENOSYS;
    switch (cmd) {
    case FUTEX_WAIT:
        r = futex_deadline((uint64_t)d, 0, 0, &deadline, &rel);
        if (r < 0) return r;
        return futex_wait(uaddr, val, deadline, FUTEX_BITSET_ANY, hint_of((uint64_t)f), rel);
    case FUTEX_WAIT_BITSET:
        if (!val3) return -EINVAL;
        r = futex_deadline((uint64_t)d, 1, realtime, &deadline, &rel);
        if (r < 0) return r;
        return futex_wait(uaddr, val, deadline, val3, 0, rel);
    case FUTEX_WAKE:
        return futex_wake(uaddr, (int)(val > 0x7fffffffu ? 0x7fffffff : val), FUTEX_BITSET_ANY,
                          hint_of((uint64_t)f));
    case FUTEX_WAKE_BITSET:
        if (!val3) return -EINVAL;
        return futex_wake(uaddr, (int)(val > 0x7fffffffu ? 0x7fffffff : val), val3, 0);
    case FUTEX_REQUEUE:
    case FUTEX_CMP_REQUEUE:
        return futex_requeue(uaddr, (int)val, (int)d, uaddr2, cmd == FUTEX_CMP_REQUEUE, val3);
    default:
        return -ENOSYS;     /* PI futexes, FUTEX_WAKE_OP, FUTEX_WAIT_REQUEUE_PI ... */
    }
}
