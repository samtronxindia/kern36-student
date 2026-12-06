/* tracefmt_iosync: see tracefmt_iosync.h. One sentence per event, plain language: the
 * output is read on a projector by students seeing it for the first time. */
#include <stdio.h>
#include <string.h>
#include "tracefmt_iosync.h"

void tfio_duration(char *buf, size_t cap, uint64_t ns) {
    if (ns < 1000) snprintf(buf, cap, "%llu ns", (unsigned long long)ns);
    else if (ns < 1000000) snprintf(buf, cap, "%llu us", (unsigned long long)(ns / 1000));
    else if (ns < 1000000000ULL)
        snprintf(buf, cap, "%llu.%llu ms", (unsigned long long)(ns / 1000000),
                 (unsigned long long)(ns / 100000 % 10));
    else
        snprintf(buf, cap, "%llu.%02llu s", (unsigned long long)(ns / 1000000000ULL),
                 (unsigned long long)(ns / 10000000 % 100));
}

void tfio_bytes(char *buf, size_t cap, uint64_t bytes) {
    if (bytes >= (1u << 20) && bytes % (1u << 20) == 0)
        snprintf(buf, cap, "%llu MiB", (unsigned long long)(bytes >> 20));
    else if (bytes >= 1024 && bytes % 1024 == 0)
        snprintf(buf, cap, "%llu KiB", (unsigned long long)(bytes >> 10));
    else
        snprintf(buf, cap, "%llu bytes", (unsigned long long)bytes);
}

const char *tfio_blk_op(int op) {
    return op == K36TR_BLK_READ ? "read" : op == K36TR_BLK_WRITE ? "write"
         : op == K36TR_BLK_FLUSH ? "flush" : "?";
}

void tfio_sync_name(char *buf, size_t cap, const struct k36_trace_event *ev) {
    if (ev->u.sync.name[0]) {
        snprintf(buf, cap, "\"%.31s\"", ev->u.sync.name);
        return;
    }
    const char *what = ev->kind >= K36TR_EV_CV_WAIT && ev->kind <= K36TR_EV_CV_BROADCAST
                           ? "condition variable" : "lock";
    snprintf(buf, cap, "%s 0x%llx", what, (unsigned long long)ev->u.sync.obj);
}

static const char *(*pid_namer)(int pid);
void tracefmt_iosync_namer(const char *(*pid_name)(int pid)) { pid_namer = pid_name; }

/* "cat(14)" if the viewer knows the name, else "pid 14" */
static const char *pidtext(char *buf, size_t cap, int pid) {
    const char *n = pid_namer ? pid_namer(pid) : NULL;
    if (n) snprintf(buf, cap, "%.15s(%d)", n, pid);
    else snprintf(buf, cap, "pid %d", pid);
    return buf;
}

static int who(char *w, size_t cap, const struct k36_trace_event *e) {
    return snprintf(w, cap, "%.15s(%d)", e->comm[0] ? e->comm : "?", e->pid);
}

/* ---- futexes: pthread mutexes, condition variables, semaphores, join (kinds 8-10) ---- */

static const char *(*addr_namer)(const struct k36_trace_event *e, uint64_t addr);
void tracefmt_iosync_addr_namer(const char *(*fn)(const struct k36_trace_event *e, uint64_t addr)) {
    addr_namer = fn;
}

const char *tfio_futex_kind(int hint) {
    switch (hint) {
    case K36_FUTEX_HINT_MUTEX: return "mutex";
    case K36_FUTEX_HINT_COND: return "condition variable";
    case K36_FUTEX_HINT_SEM: return "semaphore";
    case K36_FUTEX_HINT_JOIN: return "thread";
    case K36_FUTEX_HINT_ONCE: return "pthread_once";
    case K36_FUTEX_HINT_EXIT: return "thread";
    case K36_FUTEX_HINT_LOCK: return "C library lock";
    default: return "futex";
    }
}

/* "mutex counter_lock" (the program's symbol, if the viewer knows it) or "mutex 0x4c3010" */
void tfio_futex_name(char *buf, size_t cap, const struct k36_trace_event *e) {
    const char *sym = addr_namer ? addr_namer(e, e->u.futex.uaddr) : NULL;
    const char *k = tfio_futex_kind(e->u.futex.hint);
    if (sym) snprintf(buf, cap, "%s %s", k, sym);
    else snprintf(buf, cap, "%s 0x%llx", k, (unsigned long long)e->u.futex.uaddr);
}

/* A thread is "name(PID:TID)"; the main thread (TID = PID) just "name(PID)". */
static int thread_who(char *w, size_t cap, const struct k36_trace_event *e) {
    if (e->u.futex.tgid && e->u.futex.tgid != e->pid)
        return snprintf(w, cap, "%.15s(%d:%d)", e->comm[0] ? e->comm : "?", e->u.futex.tgid, e->pid);
    return snprintf(w, cap, "%.15s(%d)", e->comm[0] ? e->comm : "?", e->pid);
}

static int futex_line(const struct k36_trace_event *e, char *out, size_t cap, int verbose) {
    char w[48], n[80], d[32], o[48], t[48] = "";
    thread_who(w, sizeof w, e);
    tfio_futex_name(n, sizeof n, e);
    int h = e->u.futex.hint, len = 0;
    if (e->kind == K36TR_EV_FUTEX_WAIT) {
        if (e->u.futex.timeout_ns) {
            tfio_duration(d, sizeof d, e->u.futex.timeout_ns);
            snprintf(t, sizeof t, " (for at most %s)", d);
        }
        unsigned others = e->u.futex.nwait ? e->u.futex.nwait - 1 : 0;
        char ow[40] = "";
        if (others) snprintf(ow, sizeof ow, "; %u other%s already waiting", others, others == 1 ? "" : "s");
        switch (h) {
        case K36_FUTEX_HINT_MUTEX:
            len = snprintf(out, cap, "%s must WAIT for %s: another thread holds it%s%s", w, n, ow, t); break;
        case K36_FUTEX_HINT_COND:
            len = snprintf(out, cap, "%s sleeps on %s until another thread signals it (its mutex is "
                           "released while it sleeps)%s%s", w, n, ow, t); break;
        case K36_FUTEX_HINT_SEM:
            len = snprintf(out, cap, "%s must WAIT on %s: its value is 0%s%s", w, n, ow, t); break;
        case K36_FUTEX_HINT_JOIN:
            len = snprintf(out, cap, "%s waits for thread %u to end (pthread_join)%s", w, e->u.futex.val, t); break;
        case K36_FUTEX_HINT_ONCE:
            len = snprintf(out, cap, "%s waits: another thread is running the pthread_once function", w); break;
        case K36_FUTEX_HINT_LOCK:
            len = snprintf(out, cap, "%s must WAIT for the C library's lock (malloc or stdio): another thread "
                           "is inside%s", w, ow); break;
        default:
            len = snprintf(out, cap, "%s sleeps on %s (it holds %u) until another thread wakes it%s%s", w, n,
                           e->u.futex.val, ow, t);
        }
    } else if (e->kind == K36TR_EV_FUTEX_WOKE) {
        tfio_duration(d, sizeof d, e->u.futex.wait_ns);
        const char *then = h == K36_FUTEX_HINT_MUTEX ? " and tries to take it again"
                         : h == K36_FUTEX_HINT_COND ? " (it must take its mutex again, then re-check its condition)"
                         : h == K36_FUTEX_HINT_SEM ? " and tries to decrement it again" : "";
        if (e->u.futex.result == -110)
            len = snprintf(out, cap, "%s stops waiting on %s after %s: the time-out expired", w, n, d);
        else if (e->u.futex.result == -4)
            len = snprintf(out, cap, "%s stops waiting on %s after %s: a signal interrupted it", w, n, d);
        else if (h == K36_FUTEX_HINT_JOIN)
            len = snprintf(out, cap, "%s: the thread it waited for has ended, after %s", w, d);
        else
            len = snprintf(out, cap, "%s wakes up from %s after %s%s", w, n, d, then);
    } else {                                           /* FUTEX_WAKE */
        pidtext(o, sizeof o, e->u.futex.other);
        unsigned k = e->u.futex.nwoken;
        if (h == K36_FUTEX_HINT_EXIT) {
            len = snprintf(out, cap, "%s ends; %s, waiting to join it, is woken", w, o);
        } else if (!k && !e->u.futex.nmoved) {
            len = snprintf(out, cap, "%s %s %s: nobody was asleep on it", w,
                           h == K36_FUTEX_HINT_MUTEX ? "releases" : h == K36_FUTEX_HINT_SEM ? "posts" :
                           h == K36_FUTEX_HINT_COND ? "signals" : "wakes", n);
        } else if (h == K36_FUTEX_HINT_MUTEX || h == K36_FUTEX_HINT_LOCK) {
            len = snprintf(out, cap, "%s releases %s and wakes %s (%u waiting)", w, n, o, e->u.futex.nwait);
        } else if (h == K36_FUTEX_HINT_COND) {
            if (k > 1) len = snprintf(out, cap, "%s wakes everybody waiting on %s (%u threads)", w, n, k);
            else len = snprintf(out, cap, "%s signals %s: wakes %s", w, n, o);
        } else if (h == K36_FUTEX_HINT_SEM) {
            len = snprintf(out, cap, "%s posts %s: wakes %s", w, n, o);
        } else if (e->u.futex.nmoved) {
            len = snprintf(out, cap, "%s wakes %u and moves %u waiting thread%s from %s to another word "
                           "(requeue)", w, k, e->u.futex.nmoved, e->u.futex.nmoved == 1 ? "" : "s", n);
        } else {
            len = snprintf(out, cap, "%s wakes %u thread%s asleep on %s (first: %s)", w, k, k == 1 ? "" : "s", n, o);
        }
    }
    if (verbose && len > 0 && (size_t)len < cap)
        len += snprintf(out + len, cap - (size_t)len, "  [futex 0x%llx value %u, process %d]",
                        (unsigned long long)e->u.futex.uaddr, e->u.futex.val, e->u.futex.tgid);
    return len;
}

static int sync_line(const struct k36_trace_event *e, char *out, size_t cap, int verbose) {
    char w[40], n[64], d[32], o[40];
    who(w, sizeof w, e);
    tfio_sync_name(n, sizeof n, e);
    pidtext(o, sizeof o, e->u.sync.other_pid);
    switch (e->kind) {
    case K36TR_EV_LOCK_ACQUIRE:
        return snprintf(out, cap, "%s takes lock %s", w, n);
    case K36TR_EV_LOCK_WAIT:
        return snprintf(out, cap, "%s must WAIT for lock %s: it is held by %s (%u waiting)", w, n,
                        o, e->u.sync.nwait);
    case K36TR_EV_LOCK_HANDOFF:
        tfio_duration(d, sizeof d, e->u.sync.wait_ns);
        return snprintf(out, cap, "%s gets lock %s after waiting %s", w, n, d);
    case K36TR_EV_LOCK_RELEASE:
        if (e->u.sync.other_pid)
            return snprintf(out, cap, "%s releases lock %s and wakes %s (%u waiting)", w, n,
                            o, e->u.sync.nwait);
        return snprintf(out, cap, "%s releases lock %s (nobody waiting)", w, n);
    case K36TR_EV_CV_WAIT:
        return snprintf(out, cap, "%s sleeps on %s until somebody signals it (its lock is released "
                        "while it sleeps)", w, n);
    case K36TR_EV_CV_WAKE:
        tfio_duration(d, sizeof d, e->u.sync.wait_ns);
        if (e->u.sync.result)
            return snprintf(out, cap, "%s stops waiting on %s after %s: a signal interrupted it", w, n, d);
        return snprintf(out, cap, "%s wakes up from %s after %s (it must take its lock again)", w, n, d);
    case K36TR_EV_CV_SIGNAL:
        if (e->u.sync.nwoken)
            return snprintf(out, cap, "%s signals %s: wakes %s", w, n, o);
        return snprintf(out, cap, "%s signals %s: nobody is waiting, the signal is lost", w, n);
    case K36TR_EV_CV_BROADCAST:
        if (e->u.sync.nwoken)
            return snprintf(out, cap, "%s wakes everybody waiting on %s (%u process%s)", w, n,
                            e->u.sync.nwoken, e->u.sync.nwoken == 1 ? "" : "es");
        return snprintf(out, cap, "%s broadcasts on %s: nobody is waiting", w, n);
    }
    (void)verbose;
    return 0;
}

static int pipe_line(const struct k36_trace_event *e, char *out, size_t cap, int verbose) {
    char w[40], d[32];
    who(w, sizeof w, e);
    const struct k36_trace_event *x = e;
    unsigned long long id = x->u.pipe.pipe_id;
    int wr = x->u.pipe.side == K36TR_PIPE_WRITER;
    int n = 0;
    switch (e->kind) {
    case K36TR_EV_PIPE_BLOCK:
        if (wr && x->u.pipe.count >= x->u.pipe.size)
            n = snprintf(out, cap, "%s BLOCKS writing %lld bytes to pipe %llu: it is full (%u of %u bytes "
                         "used)", w, (long long)x->u.pipe.result, id, x->u.pipe.count, x->u.pipe.size);
        else if (wr)
            n = snprintf(out, cap, "%s BLOCKS writing %lld bytes to pipe %llu: only %u bytes are free "
                         "(%u of %u used)", w, (long long)x->u.pipe.result, id,
                         x->u.pipe.size - x->u.pipe.count, x->u.pipe.count, x->u.pipe.size);
        else
            n = snprintf(out, cap, "%s BLOCKS reading pipe %llu: it is empty and a writer is still "
                         "connected", w, id);
        break;
    case K36TR_EV_PIPE_WAKE:
        tfio_duration(d, sizeof d, x->u.pipe.wait_ns);
        if (x->u.pipe.result >= 0)
            n = snprintf(out, cap, "%s continues %s pipe %llu after waiting %s: %lld bytes transferred", w,
                         wr ? "writing" : "reading", id, d, (long long)x->u.pipe.result);
        else
            n = snprintf(out, cap, "%s gives up %s pipe %llu after waiting %s (%s)", w,
                         wr ? "writing" : "reading", id, d,
                         x->u.pipe.result == -4 ? "interrupted by a signal" :
                         x->u.pipe.result == -32 ? "broken pipe" : "error");
        break;
    case K36TR_EV_PIPE_EOF:
        n = snprintf(out, cap, "%s closes the last write end of pipe %llu: readers now see end of file "
                     "(%u waiting reader%s woken)", w, id, x->u.pipe.nwaiting,
                     x->u.pipe.nwaiting == 1 ? "" : "s");
        break;
    case K36TR_EV_PIPE_EPIPE:
        n = snprintf(out, cap, "%s writes to pipe %llu but nobody can read it any more: the write fails "
                     "with EPIPE and the process gets SIGPIPE", w, id);
        break;
    }
    if (verbose && n > 0 && (size_t)n < cap)
        n += snprintf(out + n, cap - (size_t)n, "  [pipe %llu: %u/%u bytes, %u reader(s), %u writer(s)]",
                      id, x->u.pipe.count, x->u.pipe.size, x->u.pipe.readers, x->u.pipe.writers);
    return n;
}

static int blk_line(const struct k36_trace_event *e, char *out, size_t cap, int verbose) {
    char w[40], b[32], d[32];
    who(w, sizeof w, e);
    const struct k36_trace_event *x = e;
    unsigned long long bytes = (unsigned long long)x->u.blk.count * x->u.blk.sector_bytes;
    tfio_bytes(b, sizeof b, bytes);
    int n;
    if (x->u.blk.op == K36TR_BLK_FLUSH) {
        if (e->kind == K36TR_EV_BLK_SUBMIT)
            return snprintf(out, cap, "%s asks %s to flush: everything written so far must be on the "
                            "disk surface before it answers", w, x->u.blk.dev);
        tfio_duration(d, sizeof d, x->u.blk.dur_ns);
        return snprintf(out, cap, "%s answered the flush after %s", x->u.blk.dev, d);
    }
    if (e->kind == K36TR_EV_BLK_SUBMIT)
        n = snprintf(out, cap, "%s asks %s to %s %s at sector %llu (%u sector%s)", w, x->u.blk.dev,
                     tfio_blk_op(x->u.blk.op), b, (unsigned long long)x->u.blk.lba, x->u.blk.count,
                     x->u.blk.count == 1 ? "" : "s");
    else {
        tfio_duration(d, sizeof d, x->u.blk.dur_ns);
        if (x->u.blk.result < 0)
            n = snprintf(out, cap, "%s %s of %s at sector %llu FAILED after %s (error %d)", x->u.blk.dev,
                         tfio_blk_op(x->u.blk.op), b, (unsigned long long)x->u.blk.lba, d, x->u.blk.result);
        else
            n = snprintf(out, cap, "%s finished the %s of %s at sector %llu in %s", x->u.blk.dev,
                         tfio_blk_op(x->u.blk.op), b, (unsigned long long)x->u.blk.lba, d);
    }
    if (verbose && n > 0 && (size_t)n < cap)
        n += snprintf(out + n, cap - (size_t)n, "  [request %llu%s]", (unsigned long long)x->u.blk.req,
                      x->u.blk.part ? ", partition" : "");
    return n;
}

static int fsj_line(const struct k36_trace_event *e, char *out, size_t cap, int verbose) {
    const struct k36_trace_event *x = e;
    unsigned long long seq = x->u.fsj.seq, a = x->u.fsj.a, b = x->u.fsj.b;
    int n = 0;
    switch (x->u.fsj.op) {
    case K36TR_J_BEGIN:
        n = snprintf(out, cap, "journal: transaction %llu begins: filesystem changes are collected "
                     "in memory first", seq);
        break;
    case K36TR_J_BLOCK:
        n = snprintf(out, cap, "journal: block %llu was changed and joins transaction %llu (%llu block%s "
                     "so far)", a, seq, b, b == 1 ? "" : "s");
        break;
    case K36TR_J_REVOKE:
        n = snprintf(out, cap, "journal: block %llu was freed: a revoke record stops older copies of it "
                     "being replayed (transaction %llu)", a, seq);
        break;
    case K36TR_J_COMMIT_START:
        n = snprintf(out, cap, "journal: committing transaction %llu: step 1, its %u block%s are written "
                     "to the JOURNAL first (log block %llu on)", seq, x->u.fsj.nblocks,
                     x->u.fsj.nblocks == 1 ? "" : "s", (unsigned long long)(x->u.fsj.jfirst + a));
        break;
    case K36TR_J_LOG_BODY:
        n = snprintf(out, cap, "journal: step 2: the copies in the journal are on the disk (flushed); "
                     "transaction %llu still has NO commit record, so after a crash it would be "
                     "ignored", seq);
        break;
    case K36TR_J_COMMIT_RECORD:
        n = snprintf(out, cap, "journal: step 3: the commit record of transaction %llu is written "
                     "(journal block %llu)", seq, (unsigned long long)(x->u.fsj.jfirst + a));
        break;
    case K36TR_J_COMMIT_DONE:
        n = snprintf(out, cap, "journal: transaction %llu is COMMITTED and flushed: it survives a crash "
                     "now, even though its blocks are not at their home places yet", seq);
        break;
    case K36TR_J_CKPT_BEGIN:
        n = snprintf(out, cap, "journal: checkpoint: %u committed block%s are copied from memory to their "
                     "HOME locations", x->u.fsj.nblocks, x->u.fsj.nblocks == 1 ? "" : "s");
        break;
    case K36TR_J_CKPT_HOME:
        n = snprintf(out, cap, "journal: checkpoint: all %u block%s are at home and flushed", x->u.fsj.nblocks,
                     x->u.fsj.nblocks == 1 ? "" : "s");
        break;
    case K36TR_J_CKPT_END:
        n = snprintf(out, cap, "journal: checkpoint done: the journal is empty again, the oldest transaction "
                     "that still counts is %llu", seq);
        break;
    case K36TR_J_REPLAY:
        if (b)
            n = snprintf(out, cap, "recovery: block %llu of transaction %llu is NOT replayed: transaction "
                         "%llu freed it later (revoke)", a, seq, b);
        else
            n = snprintf(out, cap, "recovery: block %llu is restored from transaction %llu to its home "
                         "location", a, seq);
        break;
    default:
        n = snprintf(out, cap, "journal: event %u", x->u.fsj.op);
    }
    if (verbose && n > 0 && (size_t)n < cap)
        n += snprintf(out + n, cap - (size_t)n, "  [%s, log %llu+%u]", x->u.fsj.dev,
                      (unsigned long long)x->u.fsj.jfirst, x->u.fsj.jlen);
    return n;
}

static int fsm_line(const struct k36_trace_event *e, char *out, size_t cap) {
    const struct k36_trace_event *x = e;
    char w[40];
    who(w, sizeof w, e);
    switch (x->u.fsm.op) {
    case K36TR_FS_MOUNT:
        if (x->u.fsm.a)
            return snprintf(out, cap, "mount %s: the last shutdown was not clean: replayed %llu journal "
                            "transaction%s%s", x->u.fsm.dev, (unsigned long long)x->u.fsm.a,
                            x->u.fsm.a == 1 ? "" : "s", x->u.fsm.b ? " (in memory, read-only)" : "");
        return snprintf(out, cap, "mount %s: nothing to replay, the journal is empty", x->u.fsm.dev);
    case K36TR_FS_UNMOUNT:
        return snprintf(out, cap, "unmount %s: the journal is committed and checkpointed first", x->u.fsm.dev);
    case K36TR_FS_SYNC:
        return snprintf(out, cap, "%s asked %s to make everything durable (fsync/sync): the journal commits",
                        w, x->u.fsm.dev);
    }
    return snprintf(out, cap, "filesystem event %u", x->u.fsm.op);
}

int tracefmt_iosync(const struct k36_trace_event *ev, char *out, size_t cap, int verbose) {
    if (!cap) return 0;
    int n;
    if (ev->kind >= K36TR_EV_FUTEX_WAIT && ev->kind <= K36TR_EV_FUTEX_WAKE) {
        n = futex_line(ev, out, cap, verbose);
        if (n < 0) n = 0;
        if ((size_t)n >= cap) n = (int)cap - 1;
        return n;
    }
    if (ev->kind < K36TR_EV_LOCK_ACQUIRE || ev->kind > K36TR_EV_FS_EVENT) return 0;
    if (ev->kind <= K36TR_EV_CV_BROADCAST) {
        n = sync_line(ev, out, cap, verbose);
        if (verbose && n > 0 && (size_t)n < cap)
            n += snprintf(out + n, cap - (size_t)n, "  [obj 0x%llx]", (unsigned long long)ev->u.sync.obj);
    } else if (ev->kind <= K36TR_EV_PIPE_EPIPE) n = pipe_line(ev, out, cap, verbose);
    else if (ev->kind <= K36TR_EV_BLK_DONE) n = blk_line(ev, out, cap, verbose);
    else if (ev->kind == K36TR_EV_FS_JOURNAL) n = fsj_line(ev, out, cap, verbose);
    else n = fsm_line(ev, out, cap);
    if (n < 0) n = 0;
    if ((size_t)n >= cap) n = (int)cap - 1;
    return n;
}
