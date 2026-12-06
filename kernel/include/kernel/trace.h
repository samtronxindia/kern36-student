/* Kernel event tracing: the hooks other subsystems call. Implemented by kernel/trace/.
 * The user-visible interface (system calls 1300-1301, struct k36_trace_event) is
 * user/include/k36_trace.h; the design is in docs/tracing.md.
 *
 * Every hook is called only behind ONE test of trace_on, written at the call site as
 *     if (__builtin_expect(trace_on, 0)) trace_...(...);
 * so that with tracing off the system call and interrupt paths pay one load and one
 * predicted-not-taken branch and nothing else. trace_on is nonzero exactly while a tracing
 * session is active. */
#ifndef KERNEL_TRACE_H
#define KERNEL_TRACE_H
#include <stdint.h>

struct interrupt_frame;
struct proc;
struct cred;

extern volatile int trace_on;

/* System call entry/exit (kernel/arch/x86_64/usermode.c, syscall_c). trace_sys_enter
 * returns nonzero if it recorded the entry; only then is trace_sys_exit called, with the
 * value about to go back in RAX. The state between the two lives in *st, on the stack of
 * the process making the call (a system call can sleep; another one can run meanwhile). */
struct trace_sys_state { uint64_t t0_ns; uint64_t exit_buf; long nr; int exit_arg; };
int trace_sys_enter(struct interrupt_frame *f, struct trace_sys_state *st);
void trace_sys_exit(struct trace_sys_state *st, long ret);

/* Interrupt/exception entry and handler end (kernel/arch/x86_64/interrupt.c). */
int trace_intr_enter(struct interrupt_frame *f);
void trace_intr_exit(struct interrupt_frame *f);

/* Scheduler (kernel/sched/sched.c, sched_switch): about to switch from -> to. IF=0. */
void trace_switch(struct proc *from, struct proc *to);

/* Process core (kernel/proc/): fork (child set up, not yet runnable), exec (new
 * credentials about to take effect), exit (before the process is torn down). */
void trace_fork(struct proc *parent, struct proc *child);
void trace_exec(struct proc *p, const struct cred *newcred);
void trace_exit(struct proc *p, int wait_status);

/* ---- Round 2: event producers outside kernel/trace/ (docs/tracing.md) ----------------
 * A producer builds a struct k36_trace_event (user/include/k36_trace.h) on its stack:
 *     if (!trace_event_wanted(K36TR_M_VM, p)) return;
 *     struct k36_trace_event e; trace_event_init(&e, K36TR_EV_VM_FAULT, p, 0);
 *     e.u.vm_fault.addr = ...; trace_event_emit(&e);
 * Any context; never blocks, never allocates. */
struct k36_trace_event;
int trace_event_wanted(uint32_t mask, const struct proc *p); /* session on, mask, p traced */
void trace_event_init(struct k36_trace_event *e, int kind, const struct proc *p, int cpl);
void trace_event_emit(struct k36_trace_event *e);

/* Virtual memory (agent vm: kernel/mm/vm_trace.c, kinds 32-41). Every call site tests
 * trace_on first, except trace_vm_fault, which vm_fault calls only when it is set. */
struct addr_space;
struct vm_free_stats;
int trace_vm_fault(struct addr_space *as, uint64_t va, int access); /* resolves AND records */
/* mmap / munmap / mprotect / brk / madvise: called by sys_mm.c with the state before. */
struct trace_vm_before { uint64_t rss, freed, invlpg, free_frames, brk; };
void trace_vm_before(struct addr_space *as, struct trace_vm_before *b);
void trace_vm_map(int op, uint64_t addr, uint64_t len, uint32_t prot, uint32_t flags, long ret,
                  const struct trace_vm_before *b);
void trace_vm_fork(struct proc *parent, struct proc *child);   /* right after as_clone */
void trace_vm_exec(struct proc *p, const char *path);          /* after exec_commit renamed p */
/* exit and exec: frees the address space (as as_destroy does) and records what it freed. */
#define TRACE_VM_REL_EXIT 1  /* = K36TR_REL_EXIT */
#define TRACE_VM_REL_EXEC 2  /* = K36TR_REL_EXEC */
void trace_vm_release(struct proc *p, struct addr_space *as, int why);
void trace_vm_attach(struct proc *p);  /* p became traced: snapshot of its regions */

/* ---- Round 2, block `iosync`: concurrency and persistence (kernel/trace/trace_iosync.c) ----
 * Same rule as above: call only behind `if (__builtin_expect(trace_on, 0))`. All hooks are
 * safe in any context except where said, never sleep, never allocate. Events are recorded
 * for the process on the CPU (cur_proc) when it is traced; masks K36TR_M_SYNC/_BLKIO/_FS. */
struct mutex;
struct condvar;
struct block_device;

/* Mutexes and condition variables (kernel/sched/sched.c). The wait/acquire pair: wait
 * returns the time the wait began (0 = not recorded), acquired takes it back. */
uint64_t trace_lock_wait(struct mutex *m);                 /* held by someone: about to sleep */
void trace_lock_acquired(struct mutex *m, uint64_t wait_t0); /* now ours (wait_t0 != 0: waited) */
void trace_lock_release(struct mutex *m);                  /* before the unlock wakes anybody */
uint64_t trace_cv_wait(struct condvar *cv, struct mutex *m);  /* m released, about to sleep */
void trace_cv_woke(struct condvar *cv, struct mutex *m, uint64_t t0, int result);
void trace_cv_signal(struct condvar *cv, int broadcast);   /* before the wake-up */

/* Futexes (kernel/proc/thread.c): a thread sleeps on / wakes from / wakes others of a
 * futex word. wait returns the time the wait began (0 = not recorded), woke takes it back.
 * hint = K36_FUTEX_HINT_* (0: unknown). IF=0. */
uint64_t trace_futex_wait(uint64_t uaddr, uint32_t val, uint64_t timeout_ns, uint8_t hint,
                          unsigned nwait);
void trace_futex_woke(uint64_t uaddr, uint64_t t0, int result, uint8_t hint);
void trace_futex_wake(uint64_t uaddr, int nwoken, int first, unsigned before, uint8_t hint,
                      int moved);

/* Pipes (kernel/ipc/pipe.c). snapshot of the pipe in *pi, see struct trace_pipe_info. */
struct trace_pipe_info { uint64_t id; uint32_t count, size, readers, writers; };
uint64_t trace_pipe_block(const struct trace_pipe_info *pi, int side, long want);
void trace_pipe_wake(const struct trace_pipe_info *pi, int side, uint64_t t0, long result);
void trace_pipe_eof(const struct trace_pipe_info *pi, const struct condvar *waiting);
void trace_pipe_epipe(const struct trace_pipe_info *pi);
/* Implemented by pipe.c: name a mutex/condvar that lives inside a pipe ("pipe 7 not_full");
 * returns 1 and fills out, or 0. Called from the SYNC hooks with interrupts off. */
int pipe_trace_name(const void *obj, char *out, unsigned cap);

/* Block layer (kernel/block/block.c): one SUBMIT and one DONE per request. */
struct trace_blk_state { uint64_t t0_ns, req; };
int trace_blk_submit(struct trace_blk_state *st, const struct block_device *dev, int op,
                     uint64_t lba, uint32_t count);          /* 1 if recorded */
void trace_blk_done(const struct trace_blk_state *st, const struct block_device *dev, int op,
                    uint64_t lba, uint32_t count, int result);

/* K36FS (kernel/fs/k36fs_glue.c, called through KFS_TRACE_* in fs/k36fs): op is K36TR_J_*
 * or K36TR_FS_*; dev is the device name. */
void trace_fs_journal(const char *dev, int op, uint64_t seq, uint64_t a, uint64_t b,
                      uint64_t jfirst, uint32_t jlen, uint32_t nblocks, uint32_t nrevokes);
void trace_fs_event(const char *dev, int op, uint64_t a, uint64_t b);

/* For the hook files themselves (trace.c): is an event of mask bit `bit` wanted for the
 * process on the CPU; fill a header for cur_proc; append. */
struct k36_trace_event;
int trace_ext_wanted(uint32_t bit);
void trace_ext_header(struct k36_trace_event *e, int kind);
void trace_ext_emit(struct k36_trace_event *e);
/* ---- Scheduling and process events, pacing (kernel/trace/trace_sched.c, trace.c) ----
 * Same rule: every call site tests trace_on first. IF=0 where noted. */
void trace_sched_ready(struct proc *p, int why);          /* sched_make_runnable; IF=0 */
/* sched_switch: the CPU goes to next. from_policy: next came from the policy's
 * pick_next (or is idle because the policy had nobody); 0 for the tracer and for a process
 * that only lent the CPU to the tracer. IF=0. */
void trace_sched_run(struct proc *prev, struct proc *next, int from_policy);
void trace_sched_stop(struct proc *p, int why);           /* K36TR_STOP_*; IF=0 */
void trace_sched_tick(void);                              /* timer tick: priority changes */
void trace_proc_exec(struct proc *p, const char *path);   /* before p->name changes */
void trace_proc_orphan(struct proc *child, struct proc *old_parent);  /* do_exit */
void trace_proc_reap(struct proc *parent, struct proc *zombie);        /* wait4 */
void trace_proc_signal(struct proc *target, int sig, int sender, int result, int fault);
void trace_proc_sigact(struct proc *p, int sig, int action, uint64_t handler);
void trace_thread_create(struct proc *creator, struct proc *t);       /* clone(CLONE_THREAD) */
void trace_thread_exit(struct proc *p, int wait_status);  /* a thread ends, others go on */
void trace_thread_gone(struct proc *p);   /* a thread ends: its tracing session too */
/* A blocking path about to sleep says what it waits for (K36TR_WAIT_*), for the
 * SCHED_STOP event of the sleep that follows. Process context. */
void trace_wait_hint(int what, long arg);
/* The hardware interrupt being handled (vector), 0 outside one: who woke a process. */
extern volatile uint32_t trace_cur_irq;

/* Pacing (docs/tracing.md section 12): kernel/sched/sched.c reads these. trace_pace is
 * nonzero while the session owner has pacing on: the owner (trace_pace_owner) is then
 * scheduled outside the policy. trace_held is nonzero while the system is held: the
 * policy is frozen, processes that wake up are deferred until the release. */
extern volatile int trace_pace;
extern volatile int trace_held;
extern struct proc *volatile trace_pace_owner;
/* kernel/sched/sched.c, for the trace core (IF=0): hand the processes deferred during a
 * hold to the policy; pacing went off (the owner goes back under the policy). */
int sched_pace_release(void);
void sched_pace_off(void);
struct proc *sched_pace_parked(void);
int sched_pace_deferred(void);
/* kernel/sched/sched.c: switch the policy at run time (root, through K36TR_SETSCHED). */
int sched_set_policy(const char *name);

#endif
