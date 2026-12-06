/* Process watch: a small record of what a group of processes did, for the lab grader.
 *
 * The grader's in-guest runner (labs/tools/guest/k36run.c, option -w) starts a watch
 * SESSION in the process that will run a test command. That process and everything forked
 * from it (directly or not, also across exec) are then watched. For every watched process
 * IMAGE (what runs between two execs, or between an exec and exit) the kernel counts a few
 * system calls: pipe/pipe2, fork/vfork and the dup family. When the image ends (a successful
 * execve, or exit) one record goes into a fixed buffer: pid, the pid that forked it, the
 * program name, the program it exec'd, and its counts. k36run reads the records afterwards,
 * and the lab 2 tests use them to check that `pipe` and `tsh` really call pipe() and fork()
 * themselves instead of handing the command line to /bin/sh.
 *
 * Cost: one test of p->watch_session in each of those few system calls, nothing anywhere
 * else (in particular not in the system call dispatcher, where lab 3's stretch counts). One
 * session at a time (the grader runs one command at a time); records of processes from an
 * older session, or beyond K36_WATCH_MAX, are dropped (READ reports how many there were).
 * ABI: <kernel/uapi_labs.h>, system call 1220 k36_watch. */
#include <kernel/io.h>
#include <kernel/kerrno.h>
#include <kernel/proc_internal.h>
#include <kernel/string.h>
#include <kernel/uaccess.h>
#include <kernel/uapi_labs.h>

static struct k36_watch_rec recs[K36_WATCH_MAX];
static uint32_t session;        /* current session (0: none yet) */
static long nrecs;              /* records produced in this session (may exceed K36_WATCH_MAX) */

static void add_record(struct proc *p, int end, const char *next) {
    if (!p->watch_session || p->watch_session != session) return;
    uint64_t f = irq_save();
    if (nrecs < K36_WATCH_MAX) {
        struct k36_watch_rec *r = &recs[nrecs];
        memset(r, 0, sizeof *r);
        r->pid = p->pid;
        r->parent = p->watch_parent;
        r->end = end;
        for (int i = 0; i < K36_WATCH_NCALLS; i++) r->calls[i] = p->watch_calls[i];
        strlcpy(r->name, p->name, sizeof r->name);
        if (next) strlcpy(r->next, next, sizeof r->next);
    }
    nrecs++;
    irq_restore(f);
}

/* fork: the child is watched in the parent's session, with its own (zero) counts. The
 * counts are the PROCESS's: a call made by any of its threads is counted in its leader.
 * A new thread (clone, thread.c) only joins the session. */
void watch_fork(struct proc *parent, struct proc *child) {
    struct proc *pl = parent->leader;
    child->watch_session = parent->watch_session;
    child->watch_parent = parent->tgid;
    memset(child->watch_calls, 0, sizeof child->watch_calls);
    child->labflags = parent->labflags;
    if (pl->watch_session && pl->watch_calls[K36_WATCH_FORK] < 0xFFFF)
        pl->watch_calls[K36_WATCH_FORK]++;
}

/* A successful execve, before p->name changes to the new program `newname`. */
void watch_exec(struct proc *p, const char *newname) {
    if (!p->watch_session) return;
    add_record(p, K36_WATCH_EXEC, newname);
    memset(p->watch_calls, 0, sizeof p->watch_calls);
}

void watch_exit(struct proc *p) {
    if (p->watch_session) add_record(p, K36_WATCH_EXIT, NULL);
}

void proc_watch_count(int what) {
    struct proc *p = cur_proc ? cur_proc->leader : NULL;
    if (p && p->watch_session && what >= 0 && what < K36_WATCH_NCALLS && p->watch_calls[what] < 0xFFFF)
        p->watch_calls[what]++;
}

/* Lab switches of the current process (PROC_LAB_*), inherited by fork, kept by exec. */
void proc_set_labflags(unsigned flags) {
    if (cur_proc) cur_proc->labflags |= flags;
}

int proc_has_labflags(unsigned flags) {
    return cur_proc && (cur_proc->labflags & flags) == flags;
}

long sys_k36_watch(long op, long ubuf, long max, long a3, long a4, long a5) {
    (void)a3; (void)a4; (void)a5;
    struct proc *p = cur_proc;
    if (!p) return -EINVAL;
    if (op == K36_WATCH_START) {
        uint64_t f = irq_save();
        session++;
        if (session == 0) session = 1;
        nrecs = 0;
        p->watch_session = session;
        memset(p->watch_calls, 0, sizeof p->watch_calls);
        irq_restore(f);
        return 0;
    }
    if (op == K36_WATCH_READ) {
        if (max < 0) return -EINVAL;
        long n = nrecs < K36_WATCH_MAX ? nrecs : K36_WATCH_MAX;
        if (n > max) n = max;
        if (n > 0 && copy_to_user((void *)ubuf, recs, (size_t)n * sizeof recs[0]) < 0) return -EFAULT;
        return nrecs;
    }
    return -EINVAL;
}
