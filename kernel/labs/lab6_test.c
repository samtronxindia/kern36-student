/* Lab 6 tests (run by the user program lab6test through k36_labtest, system call 1102).
 *
 * Part 1 starts several KTHREAD_PREEMPTIBLE threads running lab6_counter_thread() and checks
 * the total. Part 2 runs producers and consumers (preemptible kernel threads) through the
 * student's lab6_bb_read()/lab6_bb_write() and checks that every item arrives exactly once
 * and in order per producer, that the buffer never over/underflows, that no call returns
 * with the lock held, and that nobody sleeps forever (a watchdog diagnoses the likely bug).
 * Classic races are forced deterministically: lab6_inject_point() yields at random points
 * inside critical sections, and the "steal" tests arrange the exact interleaving in which
 * `if` instead of `while` goes wrong. Threads stuck because of a bug are left asleep (they
 * cannot be killed); their buffers are leaked on purpose so nothing reuses that memory. */
#include <kernel/file.h>
#include <kernel/io.h>
#include <kernel/kerrno.h>
#include <kernel/lab6.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/proc_internal.h>
#include <kernel/string.h>
#include <kernel/timer.h>
#include "../ipc/bounded_buffer.h"
#include "labs_internal.h"

#ifndef EPIPE
#define EPIPE 32
#endif
#define SIGUSR1_ 10

/* ---- preemption injection ---------------------------------------------------------- */

int lab6_inject;
static uint64_t rng = 88172645463325252ULL;
static uint64_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }

void lab6_inject_point(void) {
    if (lab6_inject && rnd() % (uint64_t)lab6_inject == 0) sched_yield_cpu();
}
void lab6_preempt_point(void) { lab6_inject_point(); }

static uint64_t now_ms(void) { return timer_ns() / 1000000; }

static int fails;
static int reported;

static const char *misuse_msg(void) {
    static char buf[160];
    ksnprintf(buf, sizeof buf, lab6_misuse.what ? lab6_misuse.what : "?", lab6_misuse.asked, lab6_misuse.avail);
    return buf;
}
#define FAIL(...) do { fails++; if (!reported++) kprintf("lab6: " __VA_ARGS__); } while (0)

/* Wait until *counter reaches want, or give up after ms. 1 if reached. */
static int wait_for(volatile int *counter, int want, uint64_t ms) {
    uint64_t end = now_ms() + ms;
    while (*counter < want && now_ms() < end) sched_sleep_ms(5);
    return *counter >= want;
}

/* ==== part 1: the counter ============================================================= */

static volatile long unsafe_counter;
static volatile int counter_done;
static long counter_loops;

static void unsafe_thread(void *arg) {         /* the starter's code, kept for timing */
    (void)arg;
    for (long i = 0; i < counter_loops; i++) {
        long value = unsafe_counter;
        lab6_preempt_point();
        unsafe_counter = value + 1;
    }
    uint64_t f = irq_save(); counter_done++; irq_restore(f);
}

static void student_thread(void *arg) {
    (void)arg;
    lab6_counter_thread((void *)counter_loops);
    uint64_t f = irq_save(); counter_done++; irq_restore(f);
}

/* Run n threads of loops increments; returns the total (or -1 on timeout), *ms = time. */
static long run_counter(int n, long loops, int inject, int student, uint64_t *ms) {
    counter_done = 0;
    counter_loops = loops;
    lab6_counter = 0;
    unsafe_counter = 0;
    memset(&lab6_counter_lock, 0, sizeof lab6_counter_lock);
    lab6_inject = inject;
    uint64_t t0 = timer_ns();
    for (int i = 0; i < n; i++)
        if (kthread_create(student ? "lab6-count" : "lab6-nolock", student ? student_thread : unsafe_thread,
                           0, KTHREAD_PREEMPTIBLE) < 0) { lab6_inject = 0; return -2; }
    int ok = wait_for(&counter_done, n, 60000);
    *ms = (timer_ns() - t0) / 1000000;
    lab6_inject = 0;
    if (!ok) return -1;
    return student ? lab6_counter : unsafe_counter;
}

static int t_counter(long arg) {
    int n = 4;
    long loops = arg ? 3000000 : 20000;
    uint64_t ms;
    long got = run_counter(n, loops, arg ? 0 : 6, 1, &ms);
    long want = n * loops;
    if (got == -1) {
        kprintf("lab6: counter: the %d threads did not finish within 60 s (counter = %ld). Is every "
                "mutex_lock matched by a mutex_unlock in the same loop iteration?\n", n, (long)lab6_counter);
        return 1;
    }
    kprintf("lab6: counter (%s): %d threads x %ld increments: counter = %ld, expected %ld, %lu ms\n",
            arg ? "timer preemption only" : "injected preemption", n, loops, got, want, ms);
    if (got != want) {
        kprintf("lab6: counter: %ld updates were LOST. Two threads read the same old value, both add 1 "
                "and both write: one update disappears. Protect read-add-write with "
                "mutex_lock(&lab6_counter_lock) / mutex_unlock(&lab6_counter_lock).\n", want - got);
        return 1;
    }
    return 0;
}

static int t_counter_time(void) {
    uint64_t ms_unsafe, ms_lock;
    long loops = 10000000;      /* long enough for many timer preemptions (10 ms slices) */
    long u = run_counter(2, loops, 0, 0, &ms_unsafe);
    long s = run_counter(2, loops, 0, 1, &ms_lock);
    kprintf("lab6: counter-time: without lock: counter = %ld of %ld (%ld lost), %lu ms\n", u, 2 * loops,
            2 * loops - u, ms_unsafe);
    kprintf("lab6: counter-time: your code:    counter = %ld of %ld, %lu ms (%lu.%lu x the time)\n", s, 2 * loops,
            ms_lock, ms_unsafe ? ms_lock / ms_unsafe : 0, ms_unsafe ? (ms_lock * 10 / ms_unsafe) % 10 : 0);
    return s == 2 * loops ? 0 : 1;
}

/* ==== part 2: the bounded buffer ======================================================== */

#define MAXT 16
#define REC 8                         /* every record is 8 bytes: producer id << 32 | seq */

struct bbrun {
    struct bounded_buffer *bb;
    int P, C;
    long items;                       /* per producer */
    int burst;                        /* producer naps 1 ms every `burst` items (0 = never) */
    volatile int prod_done, cons_done, started;
    struct proc *prod[MAXT], *cons[MAXT];
    volatile int in_call[2 * MAXT];   /* 1 while that thread is inside lab6_bb_read/write */
    uint8_t *seen;                    /* P * items counters */
    long last[MAXT][MAXT];            /* [consumer][producer] last seq seen */
    long consumed;
};

struct targ { struct bbrun *r; int id; };
static struct targ targs[2 * MAXT];

static void check_unlocked(struct bounded_buffer *bb, const char *fn, int64_t ret) {
    if (bb->lock.locked && bb->lock.owner == proc_current()) {
        FAIL("%s returned %ld while still holding bb->lock. Every return path must call "
             "mutex_unlock(&bb->lock) (look at the 'goto out' / early return paths).\n", fn, (long)ret);
        mutex_unlock(&bb->lock);      /* let the other threads go on */
    }
}

static void producer(void *arg) {
    struct targ *a = arg;
    struct bbrun *r = a->r;
    for (long seq = 0; seq < r->items; seq++) {
        uint64_t rec = ((uint64_t)a->id << 32) | (uint64_t)seq;
        struct io_buf in = { (char *)&rec, REC, 0, 0 };
        int broken = 0;
        r->in_call[a->id] = 1;
        int64_t n = lab6_bb_write(r->bb, &in, 0, &broken);
        r->in_call[a->id] = 0;
        check_unlocked(r->bb, "lab6_bb_write", n);
        if (n != REC) {
            FAIL("lab6_bb_write(8 bytes) returned %ld (expected 8) while a reader was waiting%s\n", (long)n,
                 n == -ENOSYS ? ": it is still the starter code" : "");
            break;
        }
        if (r->bb->count > r->bb->size) FAIL("bb->count = %lu is larger than the buffer (%lu bytes)\n", r->bb->count, r->bb->size);
        if (r->burst && seq % r->burst == 0) sched_sleep_ms(1);
    }
    uint64_t f = irq_save();
    int last = ++r->prod_done == r->P;
    irq_restore(f);
    if (last) bb_close_writer(r->bb);   /* the reference close: wakes readers for EOF */
}

static void consumer(void *arg) {
    struct targ *a = arg;
    struct bbrun *r = a->r;
    int c = a->id - MAXT;
    for (;;) {
        uint64_t rec = ~0ULL;
        struct io_buf out = { (char *)&rec, REC, 0, 0 };
        r->in_call[a->id] = 1;
        int64_t n = lab6_bb_read(r->bb, &out, 0);
        r->in_call[a->id] = 0;
        check_unlocked(r->bb, "lab6_bb_read", n);
        if (n == 0) {
            if (r->prod_done < r->P) FAIL("lab6_bb_read returned 0 (end of file) although writers are still open "
                                          "and will write more. Did a reader go on after waking up without "
                                          "checking again? (while, not if)\n");
            break;
        }
        if (n != REC) {
            FAIL("lab6_bb_read(8 bytes) returned %ld; every record written is 8 bytes, so a read must "
                 "return 8%s\n", (long)n, n == -ENOSYS ? " (it is still the starter code)" : "");
            break;
        }
        int p = (int)(rec >> 32);
        long seq = (long)(rec & 0xFFFFFFFF);
        if (p < 0 || p >= r->P || seq >= r->items) { FAIL("lab6_bb_read returned garbage 0x%lx\n", rec); break; }
        if (r->seen[p * r->items + seq]++) FAIL("item %ld of producer %d was consumed TWICE\n", seq, p);
        if (seq <= r->last[c][p]) FAIL("consumer %d got item %ld of producer %d after item %ld: out of order\n", c, seq, p, r->last[c][p]);
        r->last[c][p] = seq;
        r->consumed++;
    }
    uint64_t f = irq_save(); r->cons_done++; irq_restore(f);
}

static int on_queue(struct wait_queue *wq, struct proc *p) {
    for (struct proc *q = wq->head; q; q = q->wq_next) if (q == p) return 1;
    return 0;
}

static int queue_len(struct wait_queue *wq) {
    int n = 0;
    for (struct proc *q = wq->head; q; q = q->wq_next) n++;
    return n;
}

/* Nobody makes progress: say what the state suggests. */
static void diagnose(struct bounded_buffer *bb, struct bbrun *r, const char *what) {
    int ne = queue_len(&bb->not_empty.wq), nf = queue_len(&bb->not_full.wq), nm = queue_len(&bb->lock.wq);
    fails++;
    if (reported++) return;
    kprintf("lab6: %s: NO PROGRESS for several seconds (deadlock or lost wake-up).\n", what);
    kprintf("lab6:   buffer: %lu of %lu bytes used, readers %d, writers %d, lock %s; sleeping on "
            "not_empty: %d, on not_full: %d, on the lock: %d\n", bb->count, bb->size, bb->readers, bb->writers,
            bb->lock.locked ? "HELD" : "free", ne, nf, nm);
    int prod_on_ne = 0, cons_on_nf = 0;
    if (r) {
        for (int i = 0; i < r->P; i++) prod_on_ne += r->prod[i] && on_queue(&bb->not_empty.wq, r->prod[i]);
        for (int i = 0; i < r->C; i++) cons_on_nf += r->cons[i] && on_queue(&bb->not_full.wq, r->cons[i]);
    }
    const char *h;
    if (bb->lock.locked && nm > 0)
        h = "threads wait for the lock and its owner is not running: a return path that does not unlock, "
            "or cv_wait called with a different mutex.";
    else if (prod_on_ne)
        h = "a WRITER is asleep on not_empty: writers wait on not_full (room), readers on not_empty (data).";
    else if (cons_on_nf)
        h = "a READER is asleep on not_full: readers wait on not_empty (data), writers on not_full (room).";
    else if (ne > 0 && bb->count > 0)
        h = "readers sleep on not_empty although the buffer holds data: after bb_put the writer must wake "
            "them with cv_broadcast(&bb->not_empty) (did you wake not_full instead?).";
    else if (nf > 0 && bb->size - bb->count >= REC)
        h = "writers sleep on not_full although there is room: after bb_get the reader must wake them with "
            "cv_broadcast(&bb->not_full) (did you wake not_empty instead?).";
    else if (ne > 0 && bb->writers == 0)
        h = "readers sleep on an empty buffer although every writer has closed: before waiting, return 0 "
            "(end of file) when bb->writers == 0.";
    else if (nf > 0 && bb->readers == 0)
        h = "writers sleep although every reader has closed: the wait loop must stop when bb->readers == 0 "
            "and the write must fail with -EPIPE.";
    else
        h = "check that each side wakes the other after changing bb->count, and that the wait loops test "
            "the right condition.";
    kprintf("lab6:   hint: %s\n", h);
}

static struct bbrun *bb_setup(int P, int C, size_t size, long items, int burst) {
    struct bbrun *r = kzalloc(sizeof *r);
    struct bounded_buffer *bb = kzalloc(sizeof *bb);
    if (!r || !bb || bb_init(bb, size) < 0) return NULL;
    r->seen = kzalloc((size_t)(P * items));
    if (!r->seen) return NULL;
    r->bb = bb; r->P = P; r->C = C; r->items = items; r->burst = burst;
    for (int c = 0; c < MAXT; c++) for (int p = 0; p < MAXT; p++) r->last[c][p] = -1;
    return r;
}

/* One producer/consumer run. Returns 0 if everything arrived exactly once and in order. */
static int bb_run(int P, int C, size_t size, long items, int burst, int inject, uint64_t limit_ms) {
    char what[96];
    ksnprintf(what, sizeof what, "%d producer(s) x %d consumer(s), buffer %lu bytes, %ld items each%s%s",
              P, C, size, items, burst ? ", bursts" : "", inject ? ", injected preemption" : "");
    int f0 = fails;
    struct bbrun *r = bb_setup(P, C, size, items, burst);
    if (!r) { kprintf("lab6: out of memory\n"); return 1; }
    lab6_misuse.count = 0;
    lab6_inject = inject;
    for (int i = 0; i < C; i++) {
        targs[MAXT + i] = (struct targ){ r, MAXT + i };
        int pid = kthread_create("lab6-cons", consumer, &targs[MAXT + i], KTHREAD_PREEMPTIBLE);
        r->cons[i] = pid > 0 ? proc_by_pid(pid) : NULL;
    }
    for (int i = 0; i < P; i++) {
        targs[i] = (struct targ){ r, i };
        int pid = kthread_create("lab6-prod", producer, &targs[i], KTHREAD_PREEMPTIBLE);
        r->prod[i] = pid > 0 ? proc_by_pid(pid) : NULL;
    }
    int ok = wait_for(&r->cons_done, C, limit_ms);
    lab6_inject = 0;
    if (!ok) {
        diagnose(r->bb, r, what);
        return 1;                       /* r and the buffer are leaked: threads still use them */
    }
    if (lab6_misuse.count) FAIL("%s: %s: a wait loop let a thread go on without enough data/room.\n", what, misuse_msg());
    long missing = 0;
    for (long i = 0; i < P * items; i++) missing += r->seen[i] == 0;
    if (missing) FAIL("%s: %ld item(s) were never consumed\n", what, missing);
    kprintf("lab6: %s: %s\n", what, fails == f0 ? "ok" : "FAILED");
    bb_destroy(r->bb);
    kfree(r->bb);
    kfree(r->seen);
    kfree(r);
    return fails != f0;
}

static int t_bb_basic(void) {
    int bad = bb_run(1, 1, 4 * REC, 2000, 0, 0, 8000);
    if (!bad) bad |= bb_run(1, 1, 1 * REC, 1000, 0, 0, 8000);
    if (!bad) bad |= bb_run(1, 1, 4 * REC, 2000, 0, 5, 8000);
    return bad;
}

static int t_bb_many(void) {
    static const int cfg[][5] = {   /* P, C, size in records, items, burst */
        { 4, 1, 4, 600, 0 }, { 1, 4, 4, 2000, 0 }, { 4, 4, 1, 400, 0 }, { 8, 8, 16, 250, 0 },
        { 3, 2, 2, 400, 50 }, { 2, 6, 64, 1000, 0 }, { 6, 3, 1, 300, 25 },
    };
    int bad = 0;
    for (unsigned i = 0; i < sizeof cfg / sizeof cfg[0] && !bad; i++)
        bad |= bb_run(cfg[i][0], cfg[i][1], (size_t)cfg[i][2] * REC, cfg[i][3], cfg[i][4], i % 2 ? 4 : 0, 10000);
    return bad;
}

static int t_bb_stress(void) {
    int bad = 0;
    for (int i = 0; i < 12 && !bad; i++) {
        int P = 1 + (int)(rnd() % 10), C = 1 + (int)(rnd() % 10);
        bad |= bb_run(P, C, (size_t)(1 + rnd() % 8) * REC, 100 + (long)(rnd() % 400), (int)(rnd() % 3) * 20,
                      2 + (int)(rnd() % 6), 15000);
    }
    return bad;
}

/* ---- deterministic "the thing I was woken for is already gone" scenarios ---------------
 * These threads are NOT preemptible and injection is off: the interleaving is exact. */

struct single { struct bounded_buffer *bb; volatile int done; volatile int64_t ret; uint64_t rec; int nb; };

static void reader1(void *arg) {
    struct single *s = arg;
    struct io_buf out = { (char *)&s->rec, REC, 0, 0 };
    s->ret = lab6_bb_read(s->bb, &out, s->nb);
    check_unlocked(s->bb, "lab6_bb_read", s->ret);
    s->done = 1;
}

static void writer1(void *arg) {
    struct single *s = arg;
    struct io_buf in = { (char *)&s->rec, REC, 0, 0 };
    int broken;
    s->ret = lab6_bb_write(s->bb, &in, s->nb, &broken);
    check_unlocked(s->bb, "lab6_bb_write", s->ret);
    s->done = 1;
}

static int64_t put1(struct bounded_buffer *bb, uint64_t v, int nb, int *broken) {
    struct io_buf in = { (char *)&v, REC, 0, 0 };
    int64_t r = lab6_bb_write(bb, &in, nb, broken);
    check_unlocked(bb, "lab6_bb_write", r);
    return r;
}

static int64_t get1(struct bounded_buffer *bb, uint64_t *v, int nb) {
    struct io_buf out = { (char *)v, REC, 0, 0 };
    int64_t r = lab6_bb_read(bb, &out, nb);
    check_unlocked(bb, "lab6_bb_read", r);
    return r;
}

static struct single *new_single(size_t size) {
    struct single *s = kzalloc(sizeof *s);
    struct bounded_buffer *bb = kzalloc(sizeof *bb);
    if (!s || !bb || bb_init(bb, size) < 0) return NULL;
    s->bb = bb;
    return s;
}

static int t_bb_steal(void) {
    int f0 = fails, broken;
    uint64_t v;
    lab6_inject = 0;
    lab6_misuse.count = 0;
    /* 1. a reader is woken by a write, but another reader takes the data first */
    struct single *s = new_single(8 * REC);
    if (!s) return 1;
    kthread_create("lab6-reader", reader1, s, 0);
    sched_sleep_ms(20);                                  /* the reader runs and must wait */
    if (s->done) {
        FAIL("lab6_bb_read on an EMPTY buffer (writer still open) returned %ld instead of waiting\n", (long)s->ret);
        return 1;
    }
    if (!s->bb->not_empty.wq.head) {
        FAIL("a reader of an empty buffer must sleep on bb->not_empty (it sleeps somewhere else)\n");
        return 1;
    }
    /* We are not preemptible: until we sleep, the woken reader cannot run. */
    if (put1(s->bb, 0x1111, 0, &broken) != REC) { FAIL("lab6_bb_write of 8 bytes into an empty buffer failed\n"); return 1; }
    if (get1(s->bb, &v, 0) != REC || v != 0x1111) { FAIL("lab6_bb_read could not read back the 8 bytes just written\n"); return 1; }
    sched_sleep_ms(20);                                  /* now the woken reader runs */
    if (s->done) {
        FAIL("a reader was woken (data had been written) but, before it ran, another reader took the data. "
             "Your lab6_bb_read then returned %ld instead of going back to sleep. After cv_wait returns, "
             "the condition may be false again: use while (bb->count == 0) ..., not if.\n", (long)s->ret);
        return 1;
    }
    if (lab6_misuse.count) { FAIL("%s (woken reader did not re-check: while, not if)\n", misuse_msg()); return 1; }
    put1(s->bb, 0x2222, 0, &broken);
    sched_sleep_ms(20);
    if (!s->done || s->ret != REC || s->rec != 0x2222) {
        FAIL("after the second write the waiting reader should return 8 bytes (0x2222); done=%d ret=%ld\n", s->done, (long)s->ret);
        return 1;
    }
    kprintf("lab6: steal 1 (reader woken, data already taken): ok\n");

    /* 2. a writer is woken by a read, but another writer fills the room first */
    s = new_single(1 * REC);
    if (!s) return 1;
    put1(s->bb, 0xA, 0, &broken);                        /* full */
    s->rec = 0xB;
    kthread_create("lab6-writer", writer1, s, 0);
    sched_sleep_ms(20);
    if (s->done) { FAIL("lab6_bb_write into a FULL buffer returned %ld instead of waiting\n", (long)s->ret); return 1; }
    if (!s->bb->not_full.wq.head) { FAIL("a writer to a full buffer must sleep on bb->not_full\n"); return 1; }
    get1(s->bb, &v, 0);                                  /* room: wakes the writer ... */
    put1(s->bb, 0xC, 0, &broken);                        /* ... but we fill it again first */
    sched_sleep_ms(20);
    if (s->done || s->bb->count > s->bb->size || lab6_misuse.count) {
        FAIL("a writer was woken (room appeared) but another writer used the room first; your "
             "lab6_bb_write did not go back to sleep (returned %ld, %s). Use while, not if.\n", (long)s->ret,
             lab6_misuse.count ? misuse_msg() : "no overflow");
        return 1;
    }
    get1(s->bb, &v, 0);
    sched_sleep_ms(20);
    if (!s->done || s->ret != REC || get1(s->bb, &v, 0) != REC || v != 0xB) {
        FAIL("after room appeared again the waiting writer should have written its 8 bytes\n");
        return 1;
    }
    kprintf("lab6: steal 2 (writer woken, room already taken): ok\n");

    /* 3. two readers asleep, one write: exactly one gets the data, the other keeps waiting */
    s = new_single(4 * REC);
    struct single *s2 = kzalloc(sizeof *s2);
    if (!s || !s2) return 1;
    s2->bb = s->bb;
    kthread_create("lab6-reader", reader1, s, 0);
    kthread_create("lab6-reader", reader1, s2, 0);
    sched_sleep_ms(20);
    put1(s->bb, 0x77, 0, &broken);
    sched_sleep_ms(30);
    if (s->done + s2->done != 1) {
        FAIL("two readers waited and ONE record was written: exactly one reader must return, %d did (returned %ld, %ld)\n",
             s->done + s2->done, (long)s->ret, (long)s2->ret);
        return 1;
    }
    bb_close_writer(s->bb);
    sched_sleep_ms(20);
    if (!(s->done && s2->done) || (s->ret != 0 && s2->ret != 0)) {
        FAIL("after the writer closed, the remaining reader must get 0 (end of file)\n");
        return 1;
    }
    kprintf("lab6: steal 3 (two readers, one record): ok\n");
    return fails != f0;
}

/* ---- end of file, broken pipe, big writes (core); non-blocking and atomic (stretch) ---- */

/* Tests passed in this boot (LAB6_OK_*): `lab6test --pipebuf` lets real pipes use the
 * student's buffer only after `close` and the three stretch tests passed (a pipe that loses
 * end of file, ignores O_NONBLOCK or cannot be interrupted hangs real programs, and the
 * grader with them, for minutes). */
static unsigned stretch_ok, stretch_tried;

struct bigarg { struct bounded_buffer *bb; volatile int done; int64_t ret; size_t len; char *buf; int id;
                volatile int *left; };

/* One write of a->len bytes, then (as the only writer) close the write end. */
static void big_writer(void *arg) {
    struct bigarg *a = arg;
    struct io_buf in = { a->buf, a->len, 0, 0 };
    int broken;
    a->ret = lab6_bb_write(a->bb, &in, 0, &broken);
    check_unlocked(a->bb, "lab6_bb_write", a->ret);
    a->done = 1;
    bb_close_writer(a->bb);
}

/* Blocking reads of at most a->id bytes until end of file (or a->len bytes). */
static void piece_reader(void *arg) {
    struct bigarg *a = arg;
    size_t got = 0;
    while (got < a->len) {
        size_t want = a->len - got < (size_t)a->id ? a->len - got : (size_t)a->id;
        struct io_buf out = { a->buf + got, want, 0, 0 };
        int64_t r = lab6_bb_read(a->bb, &out, 0);
        check_unlocked(a->bb, "lab6_bb_read", r);
        if (r <= 0) { a->ret = r; break; }
        got += (size_t)r;
    }
    a->ret = a->ret < 0 ? a->ret : (int64_t)got;
    a->done = 1;
}

static void chunk_writer(void *arg) {     /* 60 atomic writes of 300 identical bytes */
    struct bigarg *a = arg;
    char chunk[300];
    for (int i = 0; i < 60; i++) {
        memset(chunk, 'A' + a->id * 8 + i % 8, sizeof chunk);   /* ids 0..2: letters A..X */
        struct io_buf in = { chunk, sizeof chunk, 0, 0 };
        int broken;
        int64_t r = lab6_bb_write(a->bb, &in, 0, &broken);
        check_unlocked(a->bb, "lab6_bb_write", r);
        if (r != (int64_t)sizeof chunk) {
            FAIL("an atomic write of 300 bytes returned %ld%s\n", (long)r, r == -ENOSYS ? " (it is still the starter code)" : "");
            break;
        }
    }
    a->done = 1;
    uint64_t f = irq_save();
    int last = --*a->left == 0;
    irq_restore(f);
    if (last) bb_close_writer(a->bb);      /* the reader then sees end of file */
}

static int t_bb_close(void) {
    int f0 = fails, broken;
    uint64_t v;
    lab6_inject = 0;
    stretch_tried |= LAB6_OK_CLOSE;
    /* EOF */
    struct single *s = new_single(8 * REC);
    if (!s) return 1;
    put1(s->bb, 1, 0, &broken); put1(s->bb, 2, 0, &broken);
    bb_close_writer(s->bb);
    int64_t a = get1(s->bb, &v, 0), b = get1(s->bb, &v, 0), c = get1(s->bb, &v, 0), d = get1(s->bb, &v, 0);
    if (a != REC || b != REC || c != 0 || d != 0) {
        FAIL("end of file: 2 records written, writer closed; reads returned %ld, %ld, %ld, %ld (expected 8, 8, 0, 0). "
             "Data still in the buffer is read first; then, with bb->writers == 0, return 0.\n", (long)a, (long)b, (long)c, (long)d);
        return 1;
    }
    kprintf("lab6: end of file after the data: ok\n");
    /* a sleeping reader is woken by the close and gets EOF */
    s = new_single(8 * REC);
    if (!s) return 1;
    kthread_create("lab6-reader", reader1, s, 0);
    sched_sleep_ms(20);
    bb_close_writer(s->bb);
    sched_sleep_ms(20);
    if (!s->done) { diagnose(s->bb, NULL, "a reader waits, then the writer closes"); return 1; }
    if (s->ret != 0) { FAIL("a waiting reader woken by the writer's close must return 0 (end of file); it returned %ld\n", (long)s->ret); return 1; }
    kprintf("lab6: waiting reader gets end of file when the writer closes: ok\n");
    /* broken pipe */
    s = new_single(8 * REC);
    if (!s) return 1;
    bb_close_reader(s->bb);
    broken = 0;
    a = put1(s->bb, 5, 0, &broken);
    if (a != -EPIPE || !broken) {
        FAIL("writing with no reader left must return -EPIPE (%d) and set *broken = 1; got %ld, *broken = %d\n", -EPIPE, (long)a, broken);
        return 1;
    }
    s = new_single(1 * REC);
    if (!s) return 1;
    put1(s->bb, 5, 0, &broken);
    s->rec = 6;
    kthread_create("lab6-writer", writer1, s, 0);
    sched_sleep_ms(20);
    bb_close_reader(s->bb);
    sched_sleep_ms(20);
    if (!s->done) { diagnose(s->bb, NULL, "a writer waits on a full buffer, then the reader closes"); return 1; }
    if (s->ret != -EPIPE) { FAIL("a writer waiting for room when the reader closes must return -EPIPE; got %ld\n", (long)s->ret); return 1; }
    kprintf("lab6: broken pipe (-EPIPE), also for a waiting writer: ok\n");
    /* a write bigger than the buffer goes through in pieces (blocking reads of 3000 bytes) */
    struct bigarg *w = kzalloc(2 * sizeof *w);
    size_t big = 40000;
    char *src = kmalloc(big), *dst = kmalloc(big);
    struct bounded_buffer *bb = kzalloc(sizeof *bb);
    if (!w || !src || !dst || !bb || bb_init(bb, 16384) < 0) return 1;
    for (size_t i = 0; i < big; i++) src[i] = (char)(i * 7 + i / 251);
    w[0] = (struct bigarg){ bb, 0, 0, big, src, 0, NULL };
    w[1] = (struct bigarg){ bb, 0, 0, big, dst, 3000, NULL };
    kthread_create("lab6-bigr", piece_reader, &w[1], KTHREAD_PREEMPTIBLE);
    kthread_create("lab6-bigw", big_writer, &w[0], KTHREAD_PREEMPTIBLE);
    uint64_t end = now_ms() + 10000;
    while (!(w[0].done && w[1].done) && now_ms() < end) sched_sleep_ms(5);
    if (!w[0].done || !w[1].done) { diagnose(bb, NULL, "one 40000-byte write through a 16384-byte buffer"); return 1; }
    if (w[1].ret != (int64_t)big || memcmp(src, dst, big) || w[0].ret != (int64_t)big) {
        FAIL("a 40000-byte write through a 16384-byte buffer: the reader got %ld bytes (%s), the write returned %ld "
             "(expected 40000)\n", (long)w[1].ret, w[1].ret == (int64_t)big && memcmp(src, dst, big) ?
             "CHANGED or in the wrong order" : "expected 40000", (long)w[0].ret);
        return 1;
    }
    kprintf("lab6: a write larger than the buffer goes through in pieces, in order: ok\n");
    if (fails == f0) stretch_ok |= LAB6_OK_CLOSE;
    return fails != f0;
}

/* Stretch (a). The calls run in kernel threads: a version that ignores nonblock goes to
 * sleep, and the test then closes the other end so that it returns (no thread is left
 * asleep, and the next tests run normally). */
static int t_bb_nonblock(void) {
    int f0 = fails, broken;
    uint64_t v;
    lab6_inject = 0;
    stretch_tried |= LAB6_OK_NONBLOCK;
    struct single *s = new_single(1 * REC);
    if (!s) return 1;
    s->nb = 1;
    kthread_create("lab6-nbread", reader1, s, 0);
    sched_sleep_ms(50);
    if (!s->done) {
        bb_close_writer(s->bb);                          /* wake it: end of file */
        sched_sleep_ms(20);
        FAIL("lab6_bb_read(nonblock = 1) on an EMPTY buffer went to sleep instead of returning -EAGAIN (%d): "
             "check nonblock in the wait loop, before waiting (stretch (a))\n", -EAGAIN);
        return 1;
    }
    if (s->ret != -EAGAIN) {
        FAIL("lab6_bb_read(nonblock = 1) on an EMPTY buffer returned %ld; expected -EAGAIN (%d)%s\n", (long)s->ret,
             -EAGAIN, s->ret == -ENOSYS ? " (it is still the starter code)" : "");
        return 1;
    }
    s = new_single(1 * REC);
    if (!s) return 1;
    put1(s->bb, 9, 0, &broken);                          /* now the buffer is full */
    s->nb = 1;
    s->rec = 10;
    kthread_create("lab6-nbwrite", writer1, s, 0);
    sched_sleep_ms(50);
    if (!s->done) {
        bb_close_reader(s->bb);                          /* wake it: broken pipe */
        sched_sleep_ms(20);
        FAIL("lab6_bb_write(nonblock = 1) into a FULL buffer went to sleep instead of returning -EAGAIN (%d): "
             "check nonblock in the wait loop, before waiting (stretch (a))\n", -EAGAIN);
        return 1;
    }
    if (s->ret != -EAGAIN) {
        FAIL("lab6_bb_write(nonblock = 1) into a FULL buffer returned %ld; expected -EAGAIN (%d)\n", (long)s->ret, -EAGAIN);
        return 1;
    }
    /* with data / room, nonblock changes nothing */
    s = new_single(4 * REC);
    if (!s) return 1;
    int64_t a = put1(s->bb, 7, 1, &broken), b = get1(s->bb, &v, 1);
    if (a != REC || b != REC || v != 7) {
        FAIL("non-blocking write into an empty buffer and read of it returned %ld and %ld (expected 8 and 8)\n", (long)a, (long)b);
        return 1;
    }
    kprintf("lab6: non-blocking reads and writes (-EAGAIN): ok\n");
    if (fails == f0) stretch_ok |= LAB6_OK_NONBLOCK;
    return fails != f0;
}

/* Stretch (c): writes of at most 4096 bytes are never interleaved. Three writers, 60 writes
 * of 300 bytes each into a 1000-byte buffer; a reader takes 50 bytes at a time, so room
 * appears in small steps and a writer that takes any room it gets splits its write. */
static int t_bb_atomic(void) {
    int f0 = fails;
    static char stream[3 * 60 * 300];
    struct bigarg *wa = kzalloc(4 * sizeof *wa);
    struct bounded_buffer *bb2 = kzalloc(sizeof *bb2);
    static volatile int left;
    if (!wa || !bb2 || bb_init(bb2, 1000) < 0) return 1;
    stretch_tried |= LAB6_OK_ATOMIC;
    lab6_misuse.count = 0;
    left = 3;
    lab6_inject = 3;
    wa[3] = (struct bigarg){ bb2, 0, 0, sizeof stream, stream, 50, NULL };
    kthread_create("lab6-atom-r", piece_reader, &wa[3], KTHREAD_PREEMPTIBLE);
    for (int i = 0; i < 3; i++) {
        wa[i] = (struct bigarg){ bb2, 0, 0, 0, 0, i, &left };
        kthread_create("lab6-atom", chunk_writer, &wa[i], KTHREAD_PREEMPTIBLE);
    }
    uint64_t end = now_ms() + 15000;
    while (!wa[3].done && now_ms() < end) sched_sleep_ms(5);
    lab6_inject = 0;
    if (!wa[3].done) { diagnose(bb2, NULL, "three writers, 60 atomic 300-byte writes each"); return 1; }
    if (fails != f0) return 1;                           /* a write failed (reported) */
    size_t n = wa[3].ret > 0 ? (size_t)wa[3].ret : 0;
    if (n != sizeof stream) {
        FAIL("three writers wrote 60 x 300 bytes each, but the reader got %lu bytes (expected %lu)\n", n, sizeof stream);
        return 1;
    }
    for (size_t i = 0; i < n; i += 300)
        for (size_t k = 1; k < 300; k++)
            if (stream[i + k] != stream[i]) {
                FAIL("three writers each wrote 300-byte blocks; the reader found a block mixed from two writers "
                     "(offset %lu). A write of at most 4096 bytes must wait until it fits completely "
                     "(stretch (c): need = bb_room_needed(total, written)).\n", i + k);
                return 1;
            }
    kprintf("lab6: writes of up to 4096 bytes are never interleaved: ok\n");
    stretch_ok |= LAB6_OK_ATOMIC;
    return 0;
}

/* Called in a user process (lab6test forks a child for it): a signal is made pending first,
 * so a blocking read/write must give up with -EINTR, unlocking on the way out. A version that
 * waits with cv_wait (not interruptible) would sleep forever: after 1.5 s a helper thread
 * closes the other end of the buffer, so the call returns anyway (0 or -EPIPE) and the test
 * can say what happened. */
struct rescue { struct single *s; int write; volatile int fired; };

static void rescue_thread(void *arg) {
    struct rescue *r = arg;
    sched_sleep_ms(1500);
    if (r->s->done) return;
    r->fired = 1;
    if (r->write) bb_close_reader(r->s->bb); else bb_close_writer(r->s->bb);
}

static int t_eintr(long write) {
    struct proc *me = proc_current();
    if (!me || me->kthread) return -EINVAL;
    struct single *s = new_single(1 * REC);
    struct rescue *rs = kzalloc(sizeof *rs);
    if (!s || !rs) return -ENOMEM;
    stretch_tried |= write ? LAB6_OK_EINTR_W : LAB6_OK_EINTR_R;
    int broken;
    if (write) put1(s->bb, 1, 0, &broken);
    *rs = (struct rescue){ s, (int)write, 0 };
    kthread_create("lab6-rescue", rescue_thread, rs, 0);
    signal_send(proc_pid(me), SIGUSR1_);
    uint64_t v = 0;
    int64_t r = write ? put1(s->bb, 2, 0, &broken) : get1(s->bb, &v, 0);
    s->done = 1;
    if (rs->fired) {
        FAIL("a %s that must wait, with a signal pending, did not return until the test closed the other end "
             "1.5 s later (then it returned %ld). The signal must end the wait: wait with cv_wait_intr(), which "
             "returns < 0 when a signal arrives, and return -EINTR (stretch (b)); cv_wait() cannot be "
             "interrupted.\n", write ? "write" : "read", (long)r);
        return 1;
    }
    if (r != -EINTR) {
        FAIL("a %s that must wait was interrupted by a signal and returned %ld; expected -EINTR (%d)%s\n",
             write ? "write" : "read", (long)r, -EINTR, r == -ENOSYS ? " (it is still the starter code)" : "");
        return 1;
    }
    if (s->bb->lock.locked) return 1;     /* already reported by check_unlocked */
    kprintf("lab6: %s interrupted by a signal returns -EINTR and unlocks: ok\n", write ? "write" : "read");
    stretch_ok |= write ? LAB6_OK_EINTR_W : LAB6_OK_EINTR_R;
    return 0;
}

long lab6_run_test(int test, long arg) {
    fails = 0;
    reported = 0;
    rng = 88172645463325252ULL + (uint64_t)test * 7919;
    switch (test) {
    case LAB6_T_COUNTER: return t_counter(arg);
    case LAB6_T_COUNTER_TIME: return t_counter_time();
    case LAB6_T_BB_BASIC: return t_bb_basic();
    case LAB6_T_BB_MANY: return t_bb_many();
    case LAB6_T_BB_STEAL: return t_bb_steal();
    case LAB6_T_BB_CLOSE: return t_bb_close();
    case LAB6_T_BB_STRESS: return t_bb_stress();
    case LAB6_T_EINTR: return t_eintr(arg);
    case LAB6_T_NONBLOCK: return t_bb_nonblock();
    case LAB6_T_ATOMIC: return t_bb_atomic();
    case LAB6_T_STRETCH_OK: return stretch_ok | stretch_tried << 8;
    case LAB6_T_PIPEBUF:
        /* lab6test --pipebuf: pipes created by the caller and its children from now on use
         * the student's functions (only once the stretch tests passed in this boot). */
        if ((stretch_ok & LAB6_OK_ALL) != LAB6_OK_ALL) return -EAGAIN;
        proc_set_labflags(PROC_LAB_PIPEBUF);
        return 0;
    case LAB6_T_PIPEBUF_MINE: return lab6_pipe_wanted();
    }
    return -EINVAL;
}
