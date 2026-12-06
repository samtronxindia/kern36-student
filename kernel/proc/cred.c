/* Credentials: who a process is, and the system calls that change it (milestone 4).
 *
 * Every process has a struct cred (<kernel/proc.h>):
 *   uid,  gid   REAL ids: who started this process (who logged in). Used by access(2), and
 *               to decide who may send signals.
 *   euid, egid  EFFECTIVE ids: what the permission checks use (kernel/fs/perm.c).
 *   suid, sgid  SAVED set-IDs: a copy of the effective id at exec time. A set-user-ID
 *               program may drop to the real id and later switch back to the saved one.
 *   groups[]    up to CRED_NGROUPS_MAX supplementary groups (set by login/su/sudo with
 *               setgroups, which only root may call).
 *
 * fork copies the whole struct; exec keeps it, except that a set-user-ID (set-group-ID)
 * executable sets euid and suid (egid and sgid) to the file's owner (group): see exec.c.
 *
 * "Privileged" below means euid == 0. Linux's rules (credentials(7), setresuid(2)) without
 * capabilities: an unprivileged process may only shuffle the ids it already has.
 *
 *   call                privileged                        unprivileged
 *   setuid(u)           uid = euid = suid = u             euid = u, if u is uid or suid
 *   setreuid(r, e)      any r, e                          r in {uid, euid}; e in {uid, euid, suid}
 *                       (both: if r was given, or e differs from the old real uid, suid = new euid)
 *   setresuid(r, e, s)  any                               each of r, e, s in {uid, euid, suid}
 *   setgid/setregid/setresgid: the same with the group ids (privilege is still euid == 0)
 *   setgroups(n, list)  n <= 16                           EPERM
 *
 * An argument of -1 means "leave this one alone" in the re/res forms; setuid(-1) is EINVAL.
 * Every change either happens completely or not at all. */
#include <kernel/kerrno.h>
#include <kernel/printk.h>
#include <kernel/proc_internal.h>
#include <kernel/string.h>
#include <kernel/uaccess.h>

#define KEEP 0xFFFFFFFFu        /* (uid_t)-1 */

const struct cred *cred_current(void) { return proc_cred(proc_current()); }

int cred_in_group(const struct cred *c, uint32_t gid) {
    if (c->egid == gid) return 1;
    for (uint32_t i = 0; i < c->ngroups && i < CRED_NGROUPS_MAX; i++)
        if (c->groups[i] == gid) return 1;
    return 0;
}

/* Is id one of the three ids an unprivileged process may switch to? */
static int is_own(uint32_t id, uint32_t r, uint32_t e, uint32_t s) { return id == r || id == e || id == s; }

/* A valid id is anything but -1 (Linux also refuses ids that do not map into the user
 * namespace; with one namespace that is exactly -1). */
static int bad_id(long v) { return (uint32_t)v == KEEP; }

/* The core of all the set*id calls: ids[0..2] = real, effective, saved; one of the three
 * pointers per kind. Returns 0 or -EPERM; changes nothing on failure. */
static long set_res(uint32_t *r, uint32_t *e, uint32_t *s, long nr, long ne, long ns, int priv) {
    uint32_t a = (uint32_t)nr, b = (uint32_t)ne, c = (uint32_t)ns;
    if (!priv) {
        if (a != KEEP && !is_own(a, *r, *e, *s)) return -EPERM;
        if (b != KEEP && !is_own(b, *r, *e, *s)) return -EPERM;
        if (c != KEEP && !is_own(c, *r, *e, *s)) return -EPERM;
    }
    if (a != KEEP) *r = a;
    if (b != KEEP) *e = b;
    if (c != KEEP) *s = c;
    return 0;
}

#define ARGS1 (void)b; (void)c; (void)d; (void)e; (void)f
#define ARGS2 (void)c; (void)d; (void)e; (void)f
#define ARGS3 (void)d; (void)e; (void)f

long sys_getuid(long a, long b, long c, long d, long e, long f) { (void)a; ARGS1; return cur_proc->cred.uid; }
long sys_geteuid(long a, long b, long c, long d, long e, long f) { (void)a; ARGS1; return cur_proc->cred.euid; }
long sys_getgid(long a, long b, long c, long d, long e, long f) { (void)a; ARGS1; return cur_proc->cred.gid; }
long sys_getegid(long a, long b, long c, long d, long e, long f) { (void)a; ARGS1; return cur_proc->cred.egid; }

static long do_setuid(long a, long b, long c, long d, long e, long f) {
    ARGS1;
    struct cred *cr = &cur_proc->cred;
    if (bad_id(a)) return -EINVAL;
    uint32_t u = (uint32_t)a;
    if (cr->euid == 0) { cr->uid = cr->euid = cr->suid = u; return 0; }
    if (u == cr->uid || u == cr->suid) { cr->euid = u; return 0; }
    return -EPERM;
}

static long do_setgid(long a, long b, long c, long d, long e, long f) {
    ARGS1;
    struct cred *cr = &cur_proc->cred;
    if (bad_id(a)) return -EINVAL;
    uint32_t g = (uint32_t)a;
    if (cr->euid == 0) { cr->gid = cr->egid = cr->sgid = g; return 0; }
    if (g == cr->gid || g == cr->sgid) { cr->egid = g; return 0; }
    return -EPERM;
}

/* setreuid(r, e): unprivileged r may only be the real or effective id (not the saved one). */
static long set_re(uint32_t *r, uint32_t *e, uint32_t *s, long nr, long ne, int priv) {
    uint32_t a = (uint32_t)nr, b = (uint32_t)ne, old_r = *r;
    if (!priv) {
        if (a != KEEP && a != *r && a != *e) return -EPERM;
        if (b != KEEP && !is_own(b, *r, *e, *s)) return -EPERM;
    }
    if (a != KEEP) *r = a;
    if (b != KEEP) *e = b;
    if (a != KEEP || (b != KEEP && b != old_r)) *s = *e;
    return 0;
}

static long do_setreuid(long a, long b, long c, long d, long e, long f) {
    ARGS2;
    struct cred *cr = &cur_proc->cred;
    return set_re(&cr->uid, &cr->euid, &cr->suid, a, b, cr->euid == 0);
}

static long do_setregid(long a, long b, long c, long d, long e, long f) {
    ARGS2;
    struct cred *cr = &cur_proc->cred;
    return set_re(&cr->gid, &cr->egid, &cr->sgid, a, b, cr->euid == 0);
}

static long do_setresuid(long a, long b, long c, long d, long e, long f) {
    ARGS3;
    struct cred *cr = &cur_proc->cred;
    return set_res(&cr->uid, &cr->euid, &cr->suid, a, b, c, cr->euid == 0);
}

static long do_setresgid(long a, long b, long c, long d, long e, long f) {
    ARGS3;
    struct cred *cr = &cur_proc->cred;
    return set_res(&cr->gid, &cr->egid, &cr->sgid, a, b, c, cr->euid == 0);
}

static long put_three(long ua, long ub, long uc, uint32_t x, uint32_t y, uint32_t z) {
    if (copy_to_user((void *)ua, &x, 4) < 0 || copy_to_user((void *)ub, &y, 4) < 0 ||
        copy_to_user((void *)uc, &z, 4) < 0) return -EFAULT;
    return 0;
}

long sys_getresuid(long a, long b, long c, long d, long e, long f) {
    ARGS3;
    const struct cred *cr = &cur_proc->cred;
    return put_three(a, b, c, cr->uid, cr->euid, cr->suid);
}

long sys_getresgid(long a, long b, long c, long d, long e, long f) {
    ARGS3;
    const struct cred *cr = &cur_proc->cred;
    return put_three(a, b, c, cr->gid, cr->egid, cr->sgid);
}

/* getgroups(size, list): size 0 asks for the count; a smaller size than needed is EINVAL. */
long sys_getgroups(long size, long ulist, long c, long d, long e, long f) {
    ARGS2;
    const struct cred *cr = &cur_proc->cred;
    if ((int)size < 0) return -EINVAL;
    if (size == 0) return cr->ngroups;
    if ((uint32_t)size < cr->ngroups) return -EINVAL;
    if (cr->ngroups && copy_to_user((void *)ulist, cr->groups, cr->ngroups * 4) < 0) return -EFAULT;
    return cr->ngroups;
}

/* setgroups(size, list): root only. The list is copied completely before anything changes. */
static long do_setgroups(long size, long ulist, long c, long d, long e, long f) {
    ARGS2;
    struct cred *cr = &cur_proc->cred;
    if (cr->euid != 0) return -EPERM;
    if ((int)size < 0 || size > CRED_NGROUPS_MAX) return -EINVAL;
    uint32_t g[CRED_NGROUPS_MAX];
    if (size && copy_from_user(g, (const void *)ulist, (size_t)size * 4) < 0) return -EFAULT;
    for (long i = 0; i < size; i++) if (g[i] == KEEP) return -EINVAL;
    memcpy(cr->groups, g, (size_t)size * 4);
    cr->ngroups = (uint32_t)size;
    return 0;
}

/* Credentials belong to the PROCESS (POSIX): a change made by one thread is copied to all
 * its threads (thread.c). Linux keeps them per thread and makes the C library broadcast
 * the change with signals; doing it here is simpler and gives the same result. */
#define SYNCED(name)                                                                     \
    long sys_##name(long a, long b, long c, long d, long e, long f) {                    \
        long r = do_##name(a, b, c, d, e, f);                                            \
        if (r == 0) thread_group_sync(cur_proc, SYNC_CRED);                              \
        return r;                                                                        \
    }
SYNCED(setuid)
SYNCED(setgid)
SYNCED(setreuid)
SYNCED(setregid)
SYNCED(setresuid)
SYNCED(setresgid)
SYNCED(setgroups)

/* ---- set-user-ID / set-group-ID execution (called by exec.c) ------------------------------ */

/* Compute the credentials a process gets when it executes a file with mode `mode` owned by
 * uid:gid. Returns 1 if the result is "secure mode" (AT_SECURE: the effective ids differ
 * from the real ones, so the C library and programs must not trust the environment). */
int cred_exec(const struct cred *old, uint32_t mode, uint32_t uid, uint32_t gid, struct cred *out) {
    *out = *old;
    if (mode & 04000) out->euid = uid;                      /* set-user-ID */
    /* set-group-ID without group execute permission means "mandatory locking" on System V;
     * Linux ignores the bit for exec then, and so do we. */
    if ((mode & 02000) && (mode & 00010)) out->egid = gid;
    out->suid = out->euid;                                  /* POSIX: saved = effective */
    out->sgid = out->egid;
    return out->euid != out->uid || out->egid != out->gid;
}
