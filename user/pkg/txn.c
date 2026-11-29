/* txn.c - transactions: how pkg changes the system without ever leaving it half-changed.
 *
 *   1. PLAN     From the solver's actions and the (already verified) package archives,
 *               compute every filesystem operation: directories to create, files to
 *               stage, files to remove, directories to remove if empty, and the new
 *               database. Refuse file conflicts between packages here, before any change.
 *   2. JOURNAL  Write the operation list to /var/lib/pkg/journal (temp file, fsync,
 *               rename, fsync the directory).
 *   3. STAGE    Create the new directories; unpack every new file under a temporary name
 *               next to its destination ("PATH.pkg-new"), fsync it, set owner and mode.
 *               Run the pre-removal scripts. Write the new database as status.new.
 *               Any failure (or Ctrl+C) in this phase -> ROLLBACK: delete the staged
 *               files and the directories we created; the system is as before.
 *   4. COMMIT   Append the line "commit" to the journal and fsync it. This one small
 *               write is the commit point: before it, recovery rolls back; after it,
 *               recovery rolls forward.
 *   5. APPLY    rename() every staged file over its destination (atomic per file: a
 *               running program keeps its old inode), delete files no longer shipped,
 *               remove emptied directories, rename status.new over status, delete the
 *               journal. Every step is idempotent, so recovery simply runs it again.
 *   6. CONFIGURE Run post-install scripts; a package whose script has not run yet is
 *               "unconfigured" in the database and is configured by the next pkg run.
 * pkg calls txn_recover() at the start of every command that changes the system, so an
 * interrupted run (power cut, kill -9, full disk) is finished or undone by the next one.
 * Signals: Ctrl+C during staging rolls back at once; between the commit point and the end
 * of APPLY, SIGINT/SIGTERM/SIGHUP/SIGQUIT are blocked. */
#include "pkgcore.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>

volatile int pkg_interrupted;

void crash_point(const char *point) {
    static char name[64];
    static long target = -1, count;
    static int init;
    if (!init) {
        init = 1;
        const char *e = getenv("PKG_CRASH");
        if (e && *e) {
            snprintf(name, sizeof name, "%s", e);
            char *colon = strchr(name, ':');
            target = 1;
            if (colon) { *colon = 0; target = strtol(colon + 1, 0, 10); }
        }
    }
    if (target < 0 || strcmp(point, name)) return;
    if (++count == target) {
        fprintf(stderr, "pkg: PKG_CRASH: simulated crash at %s #%ld\n", point, count);
        _exit(99);
    }
}

/* ---- operations and the journal ------------------------------------------------------------- */

enum { OP_MKDIR = 1, OP_STAGE, OP_REMOVE, OP_RMDIR, OP_DB };
struct op {
    int kind;
    char *a, *b, *c;          /* MKDIR: path; STAGE: tmp, final, backup|NULL; REMOVE/RMDIR/DB: path */
    uint32_t mode, uid, gid;  /* MKDIR */
};
struct ops { struct op *v; size_t n, cap; };

static struct op *op_add(struct ops *o, int kind, const char *a, const char *b, const char *c) {
    if (o->n == o->cap) { o->cap = o->cap ? o->cap * 2 : 64; o->v = xrealloc(o->v, o->cap * sizeof *o->v); }
    struct op *x = &o->v[o->n++];
    memset(x, 0, sizeof *x);
    x->kind = kind;
    x->a = a ? xstrdup(a) : 0;
    x->b = b ? xstrdup(b) : 0;
    x->c = c ? xstrdup(c) : 0;
    return x;
}
static void ops_free(struct ops *o) {
    for (size_t i = 0; i < o->n; i++) { free(o->v[i].a); free(o->v[i].b); free(o->v[i].c); }
    free(o->v);
    o->v = 0; o->n = o->cap = 0;
}

static char *journal_text(const struct ops *o) {
    struct buf b = { 0 };
    buf_puts(&b, "K36-Journal 1\n");
    for (size_t i = 0; i < o->n; i++) {
        const struct op *x = &o->v[i];
        char *a = esc_field(x->a), *bb = x->b ? esc_field(x->b) : 0, *c = x->c ? esc_field(x->c) : xstrdup("-");
        switch (x->kind) {
        case OP_MKDIR: buf_printf(&b, "mkdir %s %o %u %u\n", a, x->mode, x->uid, x->gid); break;
        case OP_STAGE: buf_printf(&b, "stage %s %s %s\n", a, bb, c); break;
        case OP_REMOVE: buf_printf(&b, "remove %s\n", a); break;
        case OP_RMDIR: buf_printf(&b, "rmdir %s\n", a); break;
        case OP_DB: buf_printf(&b, "db %s\n", a); break;
        }
        free(a); free(bb); free(c);
    }
    buf_puts(&b, "end\n");
    return buf_cstr(&b);
}

/* Parse a journal. *committed = the "commit" line is present. -1 if unreadable/garbled. */
static int journal_parse(const char *text, struct ops *o, int *committed) {
    char *t = xstrdup(text), *save = 0;
    int line = 0, ended = 0;
    *committed = 0;
    for (char *l = strtok_r(t, "\n", &save); l; l = strtok_r(0, "\n", &save)) {
        line++;
        if (line == 1) { if (strcmp(l, "K36-Journal 1")) goto bad; continue; }
        if (!strcmp(l, "end")) { ended = 1; continue; }
        if (!strcmp(l, "commit")) { if (!ended) goto bad; *committed = 1; continue; }
        char *f[6];
        int n = 0;
        char *s2 = 0;
        for (char *w = strtok_r(l, " ", &s2); w && n < 6; w = strtok_r(0, " ", &s2)) f[n++] = w;
        if (n < 2) goto bad;
        char *a = unesc_field(f[1]);
        if (!strcmp(f[0], "mkdir") && n == 5) {
            struct op *x = op_add(o, OP_MKDIR, a, 0, 0);
            x->mode = (uint32_t)strtoul(f[2], 0, 8);
            x->uid = (uint32_t)strtoul(f[3], 0, 10);
            x->gid = (uint32_t)strtoul(f[4], 0, 10);
        } else if (!strcmp(f[0], "stage") && n == 4) {
            char *b = unesc_field(f[2]), *c = strcmp(f[3], "-") ? unesc_field(f[3]) : 0;
            op_add(o, OP_STAGE, a, b, c);
            free(b); free(c);
        } else if (!strcmp(f[0], "remove") && n == 2) op_add(o, OP_REMOVE, a, 0, 0);
        else if (!strcmp(f[0], "rmdir") && n == 2) op_add(o, OP_RMDIR, a, 0, 0);
        else if (!strcmp(f[0], "db") && n == 2) op_add(o, OP_DB, a, 0, 0);
        else { free(a); goto bad; }
        free(a);
    }
    free(t);
    return ended ? 0 : -1;
bad:
    free(t);
    return -1;
}

static int exists_l(const char *logical, struct stat *st) {
    char *p = rp(logical);
    int r = lstat(p, st);
    free(p);
    return r == 0;
}

/* Undo everything before the commit point. Never touches a destination path. */
static void rollback_ops(const struct ops *o) {
    for (size_t i = 0; i < o->n; i++) {
        const struct op *x = &o->v[i];
        if (x->kind == OP_STAGE || x->kind == OP_DB) {
            char *p = rp(x->a);
            if (unlink(p) < 0 && errno != ENOENT) pkg_warn("rollback: cannot remove %s: %s", x->a, strerror(errno));
            free(p);
        }
        if (x->kind == OP_STAGE && x->c) {
            char *t = xasprintf("%s.pkg-tmp", x->c), *p = rp(t);
            unlink(p);
            free(p); free(t);
        }
    }
    for (size_t i = o->n; i-- > 0;) {
        if (o->v[i].kind != OP_MKDIR) continue;
        char *p = rp(o->v[i].a);
        rmdir(p);                         /* only if still empty: never lose user files */
        free(p);
    }
}

/* Keep a copy of the current file as `backup` (Backup-Files), atomically. */
static int make_backup(const char *final, const char *backup) {
    struct stat st;
    if (!exists_l(final, &st) || !S_ISREG(st.st_mode)) return 0;
    char *src = rp(final), *t = xasprintf("%s.pkg-tmp", backup), *tp = rp(t), *bp = rp(backup);
    int r = copy_file(src, tp, st.st_mode & 0777);
    if (r == 0 && rename(tp, bp) < 0) r = -1;
    if (r < 0) pkg_err("cannot keep a backup of %s as %s: %s", final, backup, strerror(errno));
    free(src); free(t); free(tp); free(bp);
    return r;
}

/* Everything after the commit point. Idempotent: safe to run again after a crash. */
static int rollforward_ops(const struct ops *o) {
    int bad = 0;
    struct strlist dirs = { 0, 0, 0 };
    for (size_t i = 0; i < o->n; i++) {
        const struct op *x = &o->v[i];
        if (x->kind != OP_STAGE) continue;
        struct stat st;
        if (!exists_l(x->a, &st)) continue;   /* renamed already (or never staged: identical) */
        if (x->c && make_backup(x->b, x->c) < 0) bad = 1;
        char *t = rp(x->a), *f = rp(x->b);
        if (rename(t, f) < 0) { pkg_err("cannot install %s: %s", x->b, strerror(errno)); bad = 1; }
        else {
            char *d = path_dirname(f);
            if (!sl_has(&dirs, d)) sl_add(&dirs, d);
            free(d);
        }
        free(t); free(f);
        crash_point("commit");
    }
    for (size_t i = 0; i < o->n; i++) {
        const struct op *x = &o->v[i];
        if (x->kind != OP_REMOVE) continue;
        crash_point("remove");
        struct stat st;
        if (!exists_l(x->a, &st) || S_ISDIR(st.st_mode)) continue;
        char *p = rp(x->a);
        if (unlink(p) < 0) { pkg_err("cannot remove %s: %s", x->a, strerror(errno)); bad = 1; }
        free(p);
    }
    for (size_t i = 0; i < o->n; i++) {
        const struct op *x = &o->v[i];
        if (x->kind != OP_RMDIR) continue;
        char *p = rp(x->a);
        if (rmdir(p) < 0 && errno != ENOENT && errno != ENOTEMPTY && errno != EEXIST)
            pkg_warn("cannot remove directory %s: %s", x->a, strerror(errno));
        else if (errno == ENOTEMPTY || errno == EEXIST) pkg_note("kept non-empty directory %s", x->a);
        free(p);
    }
    for (size_t i = 0; i < dirs.n; i++) fsync_dir_of(dirs.v[i]);   /* the renames are durable */
    sl_free(&dirs);
    for (size_t i = 0; i < o->n; i++) {
        const struct op *x = &o->v[i];
        if (x->kind != OP_DB) continue;
        struct stat st;
        if (!exists_l(x->a, &st)) continue;
        char *a = rp(x->a), *dbp = rp(PKG_DB_FILE);
        if (rename(a, dbp) < 0) { pkg_err("cannot install the new database: %s", strerror(errno)); bad = 1; }
        else fsync_dir_of(dbp);
        free(a); free(dbp);
    }
    crash_point("postcommit");
    return bad ? -1 : 0;
}

static int journal_remove(void) {
    char *j = rp(PKG_JOURNAL);
    int r = unlink(j);
    if (r == 0) fsync_dir_of(j);
    free(j);
    return r;
}

int txn_recover(void) {
    char *j = rp(PKG_JOURNAL), *text;
    if (read_file(j, &text, 0) < 0) {
        int e = errno;
        free(j);
        if (e == ENOENT) return 0;
        pkg_err("%s: %s", PKG_JOURNAL, strerror(e));
        return -1;
    }
    free(j);
    struct ops o = { 0, 0, 0 };
    int committed;
    if (journal_parse(text, &o, &committed) < 0) {
        /* A journal is only ever installed complete (renamed into place), so a garbled one
         * means damage beyond a crash: stop and let a human look. */
        pkg_err("%s is damaged; inspect it, then delete it to continue", PKG_JOURNAL);
        free(text);
        ops_free(&o);
        return -1;
    }
    free(text);
    int r;
    if (committed) {
        printf("pkg: completing an interrupted transaction (it had passed its commit point)...\n");
        r = rollforward_ops(&o);
    } else {
        printf("pkg: rolling back an interrupted transaction (it had not reached its commit point)...\n");
        rollback_ops(&o);
        r = 0;
    }
    if (r == 0) journal_remove();
    ops_free(&o);
    if (r == 0) printf("pkg: recovery done\n");
    return r < 0 ? -1 : 1;
}

/* ---- the database ------------------------------------------------------------------------------- */

int txn_write_db(const struct db *db) {
    struct buf b = { 0 };
    db_serialize(db, &b);
    char *p = rp(PKG_DB_FILE);
    int r = write_file_atomic(p, b.p, b.n, 0644);
    if (r < 0) pkg_err("cannot write %s: %s", PKG_DB_FILE, strerror(errno));
    free(p);
    buf_free(&b);
    return r;
}

/* ---- scripts ------------------------------------------------------------------------------------ */

static int run_script(const char *pkgname, const char *kind, const char *arg1, const char *arg2) {
    char *logical = xasprintf("%s/%s.%s", PKG_SCRIPTS, pkgname, kind);
    char *path = rp(logical);
    free(logical);
    struct stat st;
    if (stat(path, &st) < 0) { free(path); return 0; }
    char *sh = rp("/bin/sh");
    if (access(sh, X_OK) < 0) { free(sh); sh = xstrdup("/bin/sh"); }
    printf("Running %s script of %s...\n", kind, pkgname);
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) { pkg_err("fork: %s", strerror(errno)); free(sh); free(path); return -1; }
    if (pid == 0) {
        signal(SIGINT, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        char *env[] = { xasprintf("PKG_ROOT=%s", pkg_root), xasprintf("PKG_NAME=%s", pkgname),
                        "PATH=/bin:/sbin:/usr/bin", "HOME=/root", 0 };
        char *argv[] = { "sh", path, (char *)arg1, (char *)arg2, 0 };
        if (!arg2) argv[3] = 0;
        execve(sh, argv, env);
        fprintf(stderr, "pkg: cannot run %s: %s\n", sh, strerror(errno));
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) if (errno != EINTR) break;
    free(sh);
    free(path);
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) return 0;
    pkg_err("%s script of %s failed (status %d)", kind, pkgname, WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status));
    return -1;
}

static int depends_on(const struct pkginfo *a, const struct pkginfo *b) {
    for (size_t i = 0; i < a->depends.n; i++)
        for (size_t j = 0; j < a->depends.d[i].nalt; j++)
            if (dep_satisfied_by(&a->depends.d[i].alt[j], b)) return 1;
    return 0;
}

int txn_configure_pending(struct db *db, const struct txn_opts *o) {
    int bad = 0;
    /* dependency order: repeatedly configure a package none of whose dependencies is
     * still unconfigured (a cycle is broken in name order) */
    for (;;) {
        struct pkginfo *pick = 0;
        for (size_t i = 0; i < db->n; i++) {
            struct pkginfo *p = &db->pkgs[i];
            if (!p->unconfigured) continue;
            int blocked = 0;
            for (size_t k = 0; k < db->n && !blocked; k++)
                if (k != i && db->pkgs[k].unconfigured && depends_on(p, &db->pkgs[k])) blocked = 1;
            if (!blocked) { pick = p; break; }
        }
        if (!pick)
            for (size_t i = 0; i < db->n; i++) if (db->pkgs[i].unconfigured) { pick = &db->pkgs[i]; break; }
        if (!pick) break;
        crash_point("postinst");
        int r = o->run_scripts ? run_script(pick->name, "postinst", "configure", pick->version) : 0;
        if (r < 0) {
            bad = 1;
            pkg_err("%s stays unconfigured; fix the problem and run 'pkg configure'", pick->name);
            pick->unconfigured = 2;          /* skip for the rest of this run */
            continue;
        }
        pick->unconfigured = 0;
        if (txn_write_db(db) < 0) return -1;
    }
    for (size_t i = 0; i < db->n; i++) if (db->pkgs[i].unconfigured == 2) db->pkgs[i].unconfigured = 1;
    return bad ? -1 : 0;
}

/* ---- planning ------------------------------------------------------------------------------------ */

struct item {
    const struct action *a;
    const struct pkginfo *old;    /* installed version or NULL */
    struct pkginfo info;          /* new version, read from the archive (files included) */
    char *postinst, *prerm;
    const char *archive;
    char **dest;                  /* per file entry: staged destination, or NULL (dir/skip) */
};

struct pathent { const char *path; const struct pkginfo *p; const struct fentry *e; };
static int cmp_pathent(const void *a, const void *b) {
    int c = strcmp(((const struct pathent *)a)->path, ((const struct pathent *)b)->path);
    if (c) return c;
    return strcmp(((const struct pathent *)a)->p->name, ((const struct pathent *)b)->p->name);
}
static const struct pathent *pe_find(const struct pathent *v, size_t n, const char *path) {
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        int c = strcmp(v[mid].path, path);
        if (c == 0) {
            while (mid > 0 && !strcmp(v[mid - 1].path, path)) mid--;
            return &v[mid];
        }
        if (c < 0) lo = mid + 1; else hi = mid;
    }
    return 0;
}

static int hash_of(const char *logical, uint8_t out[32]) {
    char *p = rp(logical);
    int r = sha256_file(p, out, 0);
    free(p);
    return r;
}

static const struct fentry *find_entry(const struct pkginfo *p, const char *path) {
    if (!p) return 0;
    for (size_t i = 0; i < p->nfiles; i++) if (!strcmp(p->files[i].path, path)) return &p->files[i];
    return 0;
}

static int planned_dir(const struct ops *o, const char *path) {
    for (size_t i = 0; i < o->n; i++) if (o->v[i].kind == OP_MKDIR && !strcmp(o->v[i].a, path)) return 1;
    return 0;
}

static void plan_parents(struct ops *o, const struct pkginfo *p, const char *path) {
    char *d = path_dirname(path);
    if (strcmp(d, "/")) {
        plan_parents(o, p, d);
        struct stat st;
        if (!exists_l(d, &st) && !planned_dir(o, d)) {
            const struct fentry *de = find_entry(p, d);
            struct op *x = op_add(o, OP_MKDIR, d, 0, 0);
            x->mode = de && de->type == FT_DIR ? de->mode : 0755;
            x->uid = de ? de->uid : 0;
            x->gid = de ? de->gid : 0;
        }
    }
    free(d);
}

static int mounted_check(const struct pkginfo *p) {
    const char *m = st_get(&p->ctl, "Requires-Mount");
    if (!m || *pkg_root) return 0;           /* not checked inside a --root tree */
    struct stat a, b;
    char *parent = path_dirname(m);
    int ok = stat(m, &a) == 0 && stat(parent, &b) == 0 && a.st_dev != b.st_dev;
    free(parent);
    if (!ok) {
        pkg_err("%s installs files into %s, but no filesystem is mounted there.", p->name, m);
        pkg_err("Mount the EFI System Partition first (as root: mountboot), then try again.");
        return -1;
    }
    return 0;
}

/* ---- execution ----------------------------------------------------------------------------------- */

static void block_signals(int block) {
    sigset_t s;
    sigemptyset(&s);
    sigaddset(&s, SIGINT);
    sigaddset(&s, SIGTERM);
    sigaddset(&s, SIGHUP);
    sigaddset(&s, SIGQUIT);
    sigprocmask(block ? SIG_BLOCK : SIG_UNBLOCK, &s, 0);
}

static int set_owner_mode(const char *path, int is_link, uint32_t uid, uint32_t gid, uint32_t mode) {
    static int warned;
    if (geteuid() == 0) {
        int r = is_link ? lchown(path, uid, gid) : chown(path, uid, gid);
        if (r < 0 && errno != EPERM && errno != ENOSYS) return -1;
    } else if (!warned && (uid || gid)) {
        warned = 1;
        pkg_warn("not root: file owners are not set in %s", *pkg_root ? pkg_root : "/");
    }
    /* chmod after chown: chown clears the set-user-ID bit */
    if (!is_link && chmod(path, mode) < 0 && errno != EPERM) return -1;
    return 0;
}

static int stage_file(struct pkg_reader *r, const struct fentry *e, const char *tmp_logical) {
    char *tmp = rp(tmp_logical);
    unlink(tmp);                                 /* leftover of an earlier attempt */
    int rc = -1;
    if (e->type == FT_LINK) {
        if (symlink(e->target, tmp) < 0) pkg_err("%s: %s", tmp_logical, strerror(errno));
        else if (set_owner_mode(tmp, 1, e->uid, e->gid, e->mode) < 0) pkg_err("%s: %s", tmp_logical, strerror(errno));
        else rc = 0;
        free(tmp);
        return rc;
    }
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) { pkg_err("%s: %s", tmp_logical, strerror(errno)); free(tmp); return -1; }
    char *b = xmalloc(65536);
    for (;;) {
        ssize_t n = pkgr_read(r, b, 65536);
        if (n < 0) { pkg_err("%s: %s", e->path, r->err); goto out; }
        if (n == 0) break;
        if (write_all(fd, b, (size_t)n) < 0) { pkg_err("%s: %s", tmp_logical, strerror(errno)); goto out; }
    }
    if (fsync(fd) < 0 && errno != EINVAL) { pkg_err("%s: fsync: %s", tmp_logical, strerror(errno)); goto out; }
    if (close(fd) < 0) { fd = -1; pkg_err("%s: %s", tmp_logical, strerror(errno)); goto out; }
    fd = -1;
    if (set_owner_mode(tmp, 0, e->uid, e->gid, e->mode) < 0) { pkg_err("%s: %s", tmp_logical, strerror(errno)); goto out; }
    rc = 0;
out:
    if (fd >= 0) close(fd);
    free(b);
    free(tmp);
    return rc;
}

static int write_script(const char *tmp_logical, const char *text) {
    char *p = rp(tmp_logical);
    unlink(p);
    int fd = open(p, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0755);
    int r = fd < 0 ? -1 : 0;
    if (r == 0 && (write_all(fd, text, strlen(text)) < 0 || (fsync(fd) < 0 && errno != EINVAL))) r = -1;
    if (fd >= 0 && close(fd) < 0) r = -1;
    if (r < 0) pkg_err("%s: %s", tmp_logical, strerror(errno));
    free(p);
    return r;
}

static void free_items(struct item *it, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (it[i].dest) for (size_t k = 0; k < it[i].info.nfiles; k++) free(it[i].dest[k]);
        free(it[i].dest);
        free(it[i].postinst);
        free(it[i].prerm);
        pkginfo_free(&it[i].info);
    }
    free(it);
}

int txn_execute(struct db *db, const struct plan *plan, char *const *archives, const struct txn_opts *o) {
    struct item *it = xcalloc(plan->n ? plan->n : 1, sizeof *it);
    size_t nit = 0;
    struct ops ops = { 0, 0, 0 };
    struct pathent *fin = 0;
    size_t nfin = 0;
    struct db ndb = { 0, 0 };
    int rc = -1, committed = 0;
    char err[300];

    /* 1. read the new archives completely (every member's SHA-256 and the trailer) */
    for (size_t i = 0; i < plan->n; i++) {
        const struct action *a = &plan->a[i];
        if (a->act == ACT_KEEP) continue;
        struct item *x = &it[nit++];
        x->a = a;
        x->old = a->from;
        if (a->act == ACT_REMOVE) continue;
        x->archive = archives[i];
        if (pkg_read_all(archives[i], &x->info, &x->postinst, &x->prerm, err, sizeof err) < 0) {
            pkg_err("%s", err);
            goto out;
        }
        if (strcmp(x->info.name, a->to->name) || ver_cmp(x->info.version, a->to->version)) {
            pkg_err("%s: the archive contains %s %s, the index promised %s %s", archives[i],
                    x->info.name, x->info.version, a->to->name, a->to->version);
            goto out;
        }
        if (mounted_check(&x->info) < 0) goto out;
        for (size_t f = 0; f < x->info.nfiles; f++) {
            const char *p = x->info.files[f].path;
            /* pkg's own state and its temporary names are off limits to packages */
            if (str_starts(p, PKG_DB_DIR "/") || str_starts(p, "/var/cache/pkg/") || str_ends(p, ".pkg-new") ||
                str_ends(p, ".pkg-tmp") || !strcmp(p, PKG_DB_DIR) || !strcmp(p, "/var/cache/pkg")) {
                pkg_err("%s: refusing a package that contains %s", x->info.name, p);
                goto out;
            }
        }
    }

    /* 2. the new database */
    for (size_t i = 0; i < db->n; i++) {
        int changing = 0;
        for (size_t k = 0; k < nit; k++) if (!strcmp(it[k].a->name, db->pkgs[i].name)) changing = 1;
        if (changing) continue;
        ndb.pkgs = xrealloc(ndb.pkgs, (ndb.n + 1) * sizeof *ndb.pkgs);
        pkginfo_copy(&ndb.pkgs[ndb.n++], &db->pkgs[i]);
    }
    for (size_t k = 0; k < nit; k++) {
        if (it[k].a->act == ACT_REMOVE) continue;
        ndb.pkgs = xrealloc(ndb.pkgs, (ndb.n + 1) * sizeof *ndb.pkgs);
        struct pkginfo *p = &ndb.pkgs[ndb.n++];
        pkginfo_copy(p, &it[k].info);
        p->manual = it[k].a->manual;
        p->unconfigured = it[k].postinst && o->run_scripts;
        free(p->filename);
        p->filename = 0;
    }
    /* manual/auto changes of kept packages */
    for (size_t i = 0; i < plan->n; i++)
        if (plan->a[i].act == ACT_KEEP) {
            struct pkginfo *p = db_find(&ndb, plan->a[i].name);
            if (p) p->manual = plan->a[i].manual;
        }
    db_sort(&ndb);

    /* 3. ownership in the final state: two packages may share directories only */
    for (size_t i = 0; i < ndb.n; i++) nfin += ndb.pkgs[i].nfiles;
    fin = xcalloc(nfin ? nfin : 1, sizeof *fin);
    nfin = 0;
    for (size_t i = 0; i < ndb.n; i++)
        for (size_t k = 0; k < ndb.pkgs[i].nfiles; k++) {
            fin[nfin].path = ndb.pkgs[i].files[k].path;
            fin[nfin].p = &ndb.pkgs[i];
            fin[nfin].e = &ndb.pkgs[i].files[k];
            nfin++;
        }
    qsort(fin, nfin, sizeof *fin, cmp_pathent);
    for (size_t i = 0; i + 1 < nfin; i++) {
        if (strcmp(fin[i].path, fin[i + 1].path)) continue;
        if (fin[i].e->type == FT_DIR && fin[i + 1].e->type == FT_DIR) continue;
        pkg_err("file conflict: %s is in both %s and %s", fin[i].path, fin[i].p->name, fin[i + 1].p->name);
        pkg_err("(packages may share directories, never files; remove one of them first)");
        goto out;
    }

    /* 4. operations for every new file */
    for (size_t k = 0; k < nit; k++) {
        struct item *x = &it[k];
        if (x->a->act == ACT_REMOVE) continue;
        x->dest = xcalloc(x->info.nfiles ? x->info.nfiles : 1, sizeof *x->dest);
        for (size_t f = 0; f < x->info.nfiles; f++) {
            const struct fentry *e = &x->info.files[f];
            struct stat st;
            int ex = exists_l(e->path, &st);
            plan_parents(&ops, &x->info, e->path);
            if (e->type == FT_DIR) {
                if (ex && !S_ISDIR(st.st_mode)) {
                    pkg_err("%s: %s exists and is not a directory", x->info.name, e->path);
                    goto out;
                }
                if (!ex && !planned_dir(&ops, e->path)) {
                    struct op *m = op_add(&ops, OP_MKDIR, e->path, 0, 0);
                    m->mode = e->mode; m->uid = e->uid; m->gid = e->gid;
                }
                continue;
            }
            if (ex && S_ISDIR(st.st_mode)) {
                pkg_err("%s: cannot replace the directory %s with a file", x->info.name, e->path);
                goto out;
            }
            const char *final = e->path;
            char *pkgnew = 0;
            if (e->conffile && ex && S_ISREG(st.st_mode)) {
                uint8_t cur[32];
                const struct fentry *oe = 0;
                db_owner(db, e->path, &oe);
                if (hash_of(e->path, cur) < 0) { pkg_err("%s: %s", e->path, strerror(errno)); goto out; }
                if (!memcmp(cur, e->sha256, 32)) {
                    /* already identical: only fix owner and mode */
                    char *p = rp(e->path);
                    set_owner_mode(p, 0, e->uid, e->gid, e->mode);
                    free(p);
                    continue;
                }
                if (!oe || oe->type != FT_FILE || memcmp(cur, oe->sha256, 32)) {
                    pkgnew = xasprintf("%s.pkgnew", e->path);
                    printf("Configuration file %s was changed locally: keeping it; the new version "
                           "goes to %s\n", e->path, pkgnew);
                    final = pkgnew;
                }
            }
            char *tmp = xasprintf("%s.pkg-new", final);
            const char *backup = 0;
            char *bpath = 0;
            for (size_t b = 0; b < x->info.backups.n; b++) {
                const char *bk = backup_name(x->info.backups.v[b], &bpath);
                if (!strcmp(bpath, e->path) && !pkgnew) backup = bk;
                else free((char *)bk);
                free(bpath);
                bpath = 0;
            }
            op_add(&ops, OP_STAGE, tmp, final, backup);
            x->dest[f] = tmp;
            free((char *)backup);
            free(pkgnew);
        }
        /* maintainer scripts */
        const char *kinds[2] = { "postinst", "prerm" };
        const char *texts[2] = { x->postinst, x->prerm };
        for (int s = 0; s < 2; s++) {
            char *fin_s = xasprintf("%s/%s.%s", PKG_SCRIPTS, x->info.name, kinds[s]);
            if (texts[s]) {
                char *tmp = xasprintf("%s.pkg-new", fin_s);
                op_add(&ops, OP_STAGE, tmp, fin_s, 0);
                free(tmp);
            } else op_add(&ops, OP_REMOVE, fin_s, 0, 0);
            free(fin_s);
        }
    }

    /* 5. files the old versions had and nobody has afterwards */
    struct strlist rmdirs = { 0, 0, 0 };
    for (size_t k = 0; k < nit; k++) {
        struct item *x = &it[k];
        if (!x->old) continue;
        for (size_t f = 0; f < x->old->nfiles; f++) {
            const struct fentry *e = &x->old->files[f];
            if (pe_find(fin, nfin, e->path)) continue;
            if (e->type == FT_DIR) { sl_add(&rmdirs, e->path); continue; }
            if (e->conffile) {
                uint8_t cur[32];
                struct stat st;
                if (exists_l(e->path, &st) && S_ISREG(st.st_mode) && hash_of(e->path, cur) == 0 &&
                    memcmp(cur, e->sha256, 32)) {
                    printf("Configuration file %s was changed locally: keeping it\n", e->path);
                    continue;
                }
            }
            op_add(&ops, OP_REMOVE, e->path, 0, 0);
        }
        if (x->a->act == ACT_REMOVE) {
            const char *kinds[2] = { "postinst", "prerm" };
            for (int s = 0; s < 2; s++) {
                char *p = xasprintf("%s/%s.%s", PKG_SCRIPTS, x->old->name, kinds[s]);
                op_add(&ops, OP_REMOVE, p, 0, 0);
                free(p);
            }
        }
    }
    /* deepest first, so a directory is empty by the time it is tried */
    sl_sort(&rmdirs);
    for (size_t i = rmdirs.n; i-- > 0;) op_add(&ops, OP_RMDIR, rmdirs.v[i], 0, 0);
    sl_free(&rmdirs);
    char *dbnew = xasprintf("%s.new", PKG_DB_FILE);
    op_add(&ops, OP_DB, dbnew, 0, 0);

    /* 6. the journal */
    {
        char *dir = rp(PKG_SCRIPTS);
        mkdir_p(dir, 0755);
        free(dir);
        char *jt = journal_text(&ops), *jp = rp(PKG_JOURNAL);
        int r = write_file_atomic(jp, jt, strlen(jt), 0644);
        free(jt);
        free(jp);
        if (r < 0) { pkg_err("cannot write %s: %s", PKG_JOURNAL, strerror(errno)); free(dbnew); goto out; }
    }

    /* 7. stage */
    printf("Unpacking...\n");
    fflush(stdout);
    for (size_t i = 0; i < ops.n; i++) {
        struct op *x = &ops.v[i];
        if (x->kind != OP_MKDIR) continue;
        char *p = rp(x->a);
        if (mkdir(p, 0700) < 0 && errno != EEXIST) { pkg_err("mkdir %s: %s", x->a, strerror(errno)); free(p); goto rollback; }
        if (set_owner_mode(p, 0, x->uid, x->gid, x->mode) < 0) { pkg_err("%s: %s", x->a, strerror(errno)); free(p); goto rollback; }
        free(p);
    }
    for (size_t k = 0; k < nit; k++) {
        struct item *x = &it[k];
        if (x->a->act == ACT_REMOVE) continue;
        struct pkg_reader r;
        if (pkgr_open(&r, x->archive) < 0) { pkg_err("%s", r.err); pkgr_close(&r); goto rollback; }
        size_t f = 0;
        for (;;) {
            if (pkg_interrupted) { pkgr_close(&r); pkg_err("interrupted"); goto rollback; }
            struct fentry e;
            int n = pkgr_next(&r, &e);
            if (n < 0) { pkg_err("%s: %s", x->archive, r.err); pkgr_close(&r); goto rollback; }
            if (n == 0) break;
            if (f >= x->info.nfiles || strcmp(e.path, x->info.files[f].path)) {
                pkg_err("%s changed while being installed", x->archive);
                fentry_free(&e); pkgr_close(&r); goto rollback;
            }
            if (x->dest[f] && stage_file(&r, &e, x->dest[f]) < 0) { fentry_free(&e); pkgr_close(&r); goto rollback; }
            fentry_free(&e);
            f++;
            crash_point("stage");
        }
        pkgr_close(&r);
        char *sp = xasprintf("%s/%s.postinst.pkg-new", PKG_SCRIPTS, x->info.name);
        if (x->postinst && write_script(sp, x->postinst) < 0) { free(sp); goto rollback; }
        free(sp);
        sp = xasprintf("%s/%s.prerm.pkg-new", PKG_SCRIPTS, x->info.name);
        if (x->prerm && write_script(sp, x->prerm) < 0) { free(sp); goto rollback; }
        free(sp);
    }
    {   /* directories holding staged files: make the new names durable */
        struct strlist dirs = { 0, 0, 0 };
        for (size_t i = 0; i < ops.n; i++)
            if (ops.v[i].kind == OP_STAGE) {
                char *p = rp(ops.v[i].a), *d = path_dirname(p);
                if (!sl_has(&dirs, d)) sl_add(&dirs, d);
                free(p); free(d);
            }
        for (size_t i = 0; i < dirs.n; i++) fsync_dir_of(dirs.v[i]);
        sl_free(&dirs);
    }
    crash_point("staged");
    /* pre-removal scripts of the versions going away */
    if (o->run_scripts)
        for (size_t k = 0; k < nit; k++) {
            if (!it[k].old) continue;
            const char *arg = it[k].a->act == ACT_REMOVE ? "remove" : "upgrade";
            if (run_script(it[k].old->name, "prerm", arg, it[k].a->act == ACT_REMOVE ? 0 : it[k].info.version) < 0) {
                pkg_err("aborting: the pre-removal script of %s failed", it[k].old->name);
                goto rollback;
            }
        }
    if (pkg_interrupted) { pkg_err("interrupted"); goto rollback; }
    {
        struct buf b = { 0 };
        db_serialize(&ndb, &b);
        char *p = rp(dbnew);
        int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        int r = fd < 0 ? -1 : 0;
        if (r == 0 && (write_all(fd, b.p, b.n) < 0 || (fsync(fd) < 0 && errno != EINVAL))) r = -1;
        if (fd >= 0) close(fd);
        free(p);
        buf_free(&b);
        if (r < 0) { pkg_err("cannot write the new database: %s", strerror(errno)); goto rollback; }
    }
    crash_point("precommit");

    /* 8. the commit point */
    block_signals(1);
    {
        char *jp = rp(PKG_JOURNAL);
        int fd = open(jp, O_WRONLY | O_APPEND | O_CLOEXEC);
        int r = fd < 0 ? -1 : 0;
        if (r == 0 && (write_all(fd, "commit\n", 7) < 0 || (fsync(fd) < 0 && errno != EINVAL))) r = -1;
        if (fd >= 0) close(fd);
        free(jp);
        if (r < 0) { block_signals(0); pkg_err("cannot write the commit record: %s", strerror(errno)); goto rollback; }
    }
    committed = 1;
    crash_point("committed");

    /* 9. apply */
    printf("Installing...\n");
    fflush(stdout);
    if (rollforward_ops(&ops) < 0) {
        pkg_err("the transaction is committed but some steps failed; run 'pkg' again as root to retry them");
        block_signals(0);
        free(dbnew);
        goto out;
    }
    journal_remove();
    block_signals(0);
    free(dbnew);

    /* the new state is live: swap it into the caller's database, then configure */
    db_free(db);
    *db = ndb;
    memset(&ndb, 0, sizeof ndb);
    rc = txn_configure_pending(db, o) < 0 ? -1 : 0;
    goto out;

rollback:
    free(dbnew);
    printf("Rolling back...\n");
    rollback_ops(&ops);
    journal_remove();
    pkg_err("nothing was changed");
out:
    (void)committed;
    free(fin);
    db_free(&ndb);
    ops_free(&ops);
    free_items(it, nit);
    return rc;
}
