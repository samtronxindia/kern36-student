/* Kernel event tracing, concurrency and persistence: locks, condition variables, pipes,
 * disk requests and the K36FS journal (kinds 48-63, docs/tracing.md and docs/observe-iosync.md).
 *
 * This file only builds records. The ring buffer, the session and the "is this process
 * traced" decision live in trace.c (trace_ext_wanted / trace_ext_header / trace_ext_emit).
 * Every hook here is called behind one `if (__builtin_expect(trace_on, 0))` at its call
 * site, so a system without a session pays one flag test per hook point. The hooks run in
 * process context with interrupts possibly off; they never sleep and never allocate.
 *
 * Where the call sites are (all outside the lab solution blocks, so the student tree has
 * the same hooks):
 *   kernel/sched/sched.c      mutex_lock/unlock, cv_wait, cv_signal, cv_broadcast: the
 *                             primitives themselves, which lab 6 code only calls
 *   kernel/ipc/pipe.c         around bb_read/bb_write (the caller side of the lab 6 code)
 *   kernel/block/block.c      block_read/block_write/block_flush
 *   fs/k36fs/journal.c, super.c   through KFS_TRACE_* (compile to nothing on the host),
 *                             implemented in kernel/fs/k36fs_glue.c */
#define K36_TRACE_KERNEL
#include "../../user/include/k36_trace.h"
#include <kernel/block.h>
#include <kernel/core.h>
#include <kernel/lab6.h>
#include <kernel/proc_internal.h>
#include <kernel/sched.h>
#include <kernel/string.h>
#include <kernel/timer.h>
#include <kernel/trace.h>

_Static_assert(sizeof(((struct k36_trace_event *)0)->u.sync) <= 88, "u.sync fits");
_Static_assert(sizeof(((struct k36_trace_event *)0)->u.pipe) <= 88, "u.pipe fits");
_Static_assert(sizeof(((struct k36_trace_event *)0)->u.blk) <= 88, "u.blk fits");
_Static_assert(sizeof(((struct k36_trace_event *)0)->u.fsj) <= 88, "u.fsj fits");
_Static_assert(sizeof(((struct k36_trace_event *)0)->u.fsm) <= 88, "u.fsm fits");
_Static_assert(sizeof(((struct k36_trace_event *)0)->u.futex) <= 88, "u.futex fits");
_Static_assert(sizeof(((struct k36_trace_event *)0)->u.thread) <= 88, "u.thread fits");
_Static_assert(__builtin_offsetof(struct k36_trace_event, u.sync.name) == 80, "u.sync.name offset");

/* ---- locks and condition variables ------------------------------------------------- */

static unsigned wq_count(const struct wait_queue *wq) {
    unsigned n = 0;
    for (const struct proc *p = wq->head; p; p = p->wq_next) n++;
    return n;
}

/* What the kernel calls this lock or condition variable: pipes name theirs ("pipe 7
 * not_full"), the lab 6 counter lock has a name; anything else stays unnamed and the viewer
 * shows the address. */
static void sync_name(const void *obj, char *out, unsigned cap) {
    out[0] = 0;
    if (pipe_trace_name(obj, out, cap)) return;
    if (obj == (const void *)&lab6_counter_lock) strlcpy(out, "lab6_counter_lock", cap);
}

static void sync_fill(struct k36_trace_event *e, int kind, const void *obj) {
    trace_ext_header(e, kind);
    e->u.sync.obj = (uint64_t)(uintptr_t)obj;
    sync_name(obj, e->u.sync.name, sizeof e->u.sync.name);
}

uint64_t trace_lock_wait(struct mutex *m) {
    if (!trace_ext_wanted(K36TR_M_SYNC)) return 0;
    struct k36_trace_event e;
    sync_fill(&e, K36TR_EV_LOCK_WAIT, m);
    e.u.sync.other_pid = m->owner ? m->owner->pid : 0;
    e.u.sync.nwait = wq_count(&m->wq) + 1;
    trace_ext_emit(&e);
    return e.ts_ns ? e.ts_ns : 1;
}

void trace_lock_acquired(struct mutex *m, uint64_t wait_t0) {
    if (!trace_ext_wanted(K36TR_M_SYNC)) return;
    struct k36_trace_event e;
    sync_fill(&e, wait_t0 ? K36TR_EV_LOCK_HANDOFF : K36TR_EV_LOCK_ACQUIRE, m);
    if (wait_t0) {
        uint64_t now = timer_ns();
        e.u.sync.wait_ns = now > wait_t0 ? now - wait_t0 : 0;
    }
    e.u.sync.nwait = wq_count(&m->wq);
    trace_ext_emit(&e);
}

void trace_lock_release(struct mutex *m) {
    if (!trace_ext_wanted(K36TR_M_SYNC)) return;
    struct k36_trace_event e;
    sync_fill(&e, K36TR_EV_LOCK_RELEASE, m);
    e.u.sync.other_pid = m->wq.head ? m->wq.head->pid : 0;
    e.u.sync.nwait = wq_count(&m->wq);
    trace_ext_emit(&e);
}

uint64_t trace_cv_wait(struct condvar *cv, struct mutex *m) {
    if (!trace_ext_wanted(K36TR_M_SYNC)) return 0;
    struct k36_trace_event e;
    sync_fill(&e, K36TR_EV_CV_WAIT, cv);
    e.u.sync.obj2 = (uint64_t)(uintptr_t)m;
    e.u.sync.nwait = wq_count(&cv->wq) + 1;
    trace_ext_emit(&e);
    return e.ts_ns ? e.ts_ns : 1;
}

void trace_cv_woke(struct condvar *cv, struct mutex *m, uint64_t t0, int result) {
    if (!t0 || !trace_ext_wanted(K36TR_M_SYNC)) return;
    struct k36_trace_event e;
    sync_fill(&e, K36TR_EV_CV_WAKE, cv);
    e.u.sync.obj2 = (uint64_t)(uintptr_t)m;
    uint64_t now = timer_ns();
    e.u.sync.wait_ns = now > t0 ? now - t0 : 0;
    e.u.sync.result = result;
    e.u.sync.nwait = wq_count(&cv->wq);
    trace_ext_emit(&e);
}

void trace_cv_signal(struct condvar *cv, int broadcast) {
    if (!trace_ext_wanted(K36TR_M_SYNC)) return;
    struct k36_trace_event e;
    sync_fill(&e, broadcast ? K36TR_EV_CV_BROADCAST : K36TR_EV_CV_SIGNAL, cv);
    unsigned n = wq_count(&cv->wq);
    e.u.sync.nwait = n;
    e.u.sync.nwoken = broadcast ? n : (n ? 1 : 0);
    e.u.sync.other_pid = cv->wq.head ? cv->wq.head->pid : 0;
    trace_ext_emit(&e);
}

/* ---- futexes: thread synchronization in user space (kernel/proc/thread.c) -------------
 * The C library's locks only call the kernel when a thread must sleep or wake somebody,
 * so these events show exactly the contended moments: a thread that blocks on a mutex
 * held by another thread, sleeps on a condition variable, is woken by an unlock, a signal
 * or a broadcast. Mask K36TR_M_SYNC (with the kernel's own locks), kinds 8-10. */

static void futex_fill(struct k36_trace_event *e, int kind, uint64_t uaddr, uint8_t hint) {
    trace_ext_header(e, kind);
    e->u.futex.uaddr = uaddr;
    e->u.futex.tgid = cur_proc ? cur_proc->tgid : 0;
    e->u.futex.hint = hint;
}

uint64_t trace_futex_wait(uint64_t uaddr, uint32_t val, uint64_t timeout_ns, uint8_t hint,
                          unsigned nwait) {
    if (!trace_ext_wanted(K36TR_M_SYNC)) return 0;
    struct k36_trace_event e;
    futex_fill(&e, K36TR_EV_FUTEX_WAIT, uaddr, hint);
    e.u.futex.val = val;
    e.u.futex.timeout_ns = timeout_ns;
    e.u.futex.nwait = nwait;
    trace_ext_emit(&e);
    return e.ts_ns ? e.ts_ns : 1;
}

void trace_futex_woke(uint64_t uaddr, uint64_t t0, int result, uint8_t hint) {
    if (!t0 || !trace_ext_wanted(K36TR_M_SYNC)) return;
    struct k36_trace_event e;
    futex_fill(&e, K36TR_EV_FUTEX_WOKE, uaddr, hint);
    uint64_t now = timer_ns();
    e.u.futex.wait_ns = now > t0 ? now - t0 : 0;
    e.u.futex.result = result;
    trace_ext_emit(&e);
}

void trace_futex_wake(uint64_t uaddr, int nwoken, int first, unsigned before, uint8_t hint,
                      int moved) {
    if (!trace_ext_wanted(K36TR_M_SYNC)) return;
    struct k36_trace_event e;
    futex_fill(&e, K36TR_EV_FUTEX_WAKE, uaddr, hint);
    e.u.futex.nwoken = (uint32_t)nwoken;
    e.u.futex.other = first;
    e.u.futex.nwait = before;
    e.u.futex.nmoved = (uint32_t)moved;
    trace_ext_emit(&e);
}

/* ---- pipes -------------------------------------------------------------------------- */

static void pipe_fill(struct k36_trace_event *e, int kind, const struct trace_pipe_info *pi,
                      int side) {
    trace_ext_header(e, kind);
    e->u.pipe.pipe_id = pi->id;
    e->u.pipe.count = pi->count;
    e->u.pipe.size = pi->size;
    e->u.pipe.readers = pi->readers;
    e->u.pipe.writers = pi->writers;
    e->u.pipe.side = (uint8_t)side;
}

uint64_t trace_pipe_block(const struct trace_pipe_info *pi, int side, long want) {
    if (!trace_ext_wanted(K36TR_M_SYNC)) return 0;
    struct k36_trace_event e;
    pipe_fill(&e, K36TR_EV_PIPE_BLOCK, pi, side);
    e.u.pipe.result = want;
    trace_ext_emit(&e);
    return e.ts_ns ? e.ts_ns : 1;
}

void trace_pipe_wake(const struct trace_pipe_info *pi, int side, uint64_t t0, long result) {
    if (!t0 || !trace_ext_wanted(K36TR_M_SYNC)) return;
    struct k36_trace_event e;
    pipe_fill(&e, K36TR_EV_PIPE_WAKE, pi, side);
    uint64_t now = timer_ns();
    e.u.pipe.wait_ns = now > t0 ? now - t0 : 0;
    e.u.pipe.result = result;
    trace_ext_emit(&e);
}

void trace_pipe_eof(const struct trace_pipe_info *pi, const struct condvar *waiting) {
    if (!trace_ext_wanted(K36TR_M_SYNC)) return;
    struct k36_trace_event e;
    pipe_fill(&e, K36TR_EV_PIPE_EOF, pi, K36TR_PIPE_WRITER);
    e.u.pipe.nwaiting = wq_count(&waiting->wq);
    trace_ext_emit(&e);
}

void trace_pipe_epipe(const struct trace_pipe_info *pi) {
    if (!trace_ext_wanted(K36TR_M_SYNC)) return;
    struct k36_trace_event e;
    pipe_fill(&e, K36TR_EV_PIPE_EPIPE, pi, K36TR_PIPE_WRITER);
    trace_ext_emit(&e);
}

/* ---- block requests ----------------------------------------------------------------- */

static uint64_t blk_reqs;

static void blk_fill(struct k36_trace_event *e, int kind, const struct block_device *dev, int op,
                     uint64_t lba, uint32_t count) {
    trace_ext_header(e, kind);
    e->u.blk.lba = lba;
    e->u.blk.count = count;
    e->u.blk.sector_bytes = dev->sector_size;
    e->u.blk.op = (uint8_t)op;
    e->u.blk.part = dev->parent ? 1 : 0;
    strlcpy(e->u.blk.dev, dev->name, sizeof e->u.blk.dev);
}

int trace_blk_submit(struct trace_blk_state *st, const struct block_device *dev, int op,
                     uint64_t lba, uint32_t count) {
    if (!trace_ext_wanted(K36TR_M_BLKIO)) return 0;
    struct k36_trace_event e;
    blk_fill(&e, K36TR_EV_BLK_SUBMIT, dev, op, lba, count);
    st->req = ++blk_reqs;
    e.u.blk.req = st->req;
    trace_ext_emit(&e);
    st->t0_ns = e.ts_ns;
    return 1;
}

void trace_blk_done(const struct trace_blk_state *st, const struct block_device *dev, int op,
                    uint64_t lba, uint32_t count, int result) {
    if (!trace_ext_wanted(K36TR_M_BLKIO)) return;
    struct k36_trace_event e;
    blk_fill(&e, K36TR_EV_BLK_DONE, dev, op, lba, count);
    e.u.blk.req = st->req;
    e.u.blk.result = result;
    uint64_t now = timer_ns();
    e.u.blk.dur_ns = now > st->t0_ns ? now - st->t0_ns : 0;
    trace_ext_emit(&e);
}

/* ---- K36FS --------------------------------------------------------------------------- */

void trace_fs_journal(const char *dev, int op, uint64_t seq, uint64_t a, uint64_t b,
                      uint64_t jfirst, uint32_t jlen, uint32_t nblocks, uint32_t nrevokes) {
    if (!trace_ext_wanted(K36TR_M_FS)) return;
    struct k36_trace_event e;
    trace_ext_header(&e, K36TR_EV_FS_JOURNAL);
    e.u.fsj.seq = seq;
    e.u.fsj.a = a;
    e.u.fsj.b = b;
    e.u.fsj.jfirst = jfirst;
    e.u.fsj.jlen = jlen;
    e.u.fsj.nblocks = nblocks;
    e.u.fsj.nrevokes = nrevokes;
    e.u.fsj.op = (uint8_t)op;
    strlcpy(e.u.fsj.dev, dev ? dev : "", sizeof e.u.fsj.dev);
    trace_ext_emit(&e);
}

void trace_fs_event(const char *dev, int op, uint64_t a, uint64_t b) {
    if (!trace_ext_wanted(K36TR_M_FS)) return;
    struct k36_trace_event e;
    trace_ext_header(&e, K36TR_EV_FS_EVENT);
    e.u.fsm.a = a;
    e.u.fsm.b = b;
    e.u.fsm.op = (uint8_t)op;
    strlcpy(e.u.fsm.dev, dev ? dev : "", sizeof e.u.fsm.dev);
    trace_ext_emit(&e);
}
