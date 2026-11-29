/* pkg - the kern36 package manager. See `pkg help`, /usr/share/doc/pkg.txt and
 * docs/packages.md. Commands that change the system need root (use sudo); queries work
 * for everyone. --root DIR operates on a system tree at DIR instead of / (used by the
 * tests on the build host and to prepare images). */
#include "pkgcore.h"
#include <sha256.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

static struct source *srcs;
static size_t nsrc;
static int opt_yes, opt_root, opt_noscripts, opt_force_essential, opt_reinstall;
static int lock_fd = -1;
static char *lock_path;

static char *absolute_path(const char *p);

/* ---- sources ------------------------------------------------------------------------------------ */

static char *source_id(const char *url) {
    const char *u = url;
    const char *s = strstr(u, "://");
    struct buf b = { 0 };
    if (s) { buf_add(&b, u, (size_t)(s - u)); buf_puts(&b, "_"); u = s + 3; }
    for (; *u; u++) {
        char c = *u;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-')) c = '_';
        buf_add(&b, &c, 1);
    }
    char *id = buf_cstr(&b);
    size_t n = strlen(id);
    while (n && id[n - 1] == '_') id[--n] = 0;
    if (n > 80) {                       /* long URLs: a prefix plus a hash of the whole */
        uint8_t h[32];
        char hx[17];
        sha256(url, strlen(url), h);
        hex_encode(hx, h, 8);
        char *x = xasprintf("%.60s_%s", id, hx);
        free(id);
        return x;
    }
    return id;
}

static void parse_sources_file(const char *logical) {
    char *p = rp(logical), *text;
    if (read_file(p, &text, 0) < 0) {
        if (errno != ENOENT) pkg_warn("%s: %s", logical, strerror(errno));
        free(p);
        return;
    }
    free(p);
    char *save = 0;
    int line = 0;
    char *t = text;
    for (char *l = strsep(&t, "\n"); l; l = strsep(&t, "\n")) {
        line++;
        char *c = strchr(l, '#');
        if (c) *c = 0;
        l = str_trim(l);
        if (!*l) continue;
        char *w[16];
        int n = 0;
        for (char *x = strtok_r(l, " \t[]", &save); x && n < 16; x = strtok_r(0, " \t[]", &save)) w[n++] = x;
        if (n < 2 || strcmp(w[0], "repo")) { pkg_warn("%s:%d: expected 'repo URL [options]'", logical, line); continue; }
        struct source s;
        memset(&s, 0, sizeof s);
        s.url = xstrdup(w[1]);
        size_t ul = strlen(s.url);
        while (ul > 1 && s.url[ul - 1] == '/') s.url[--ul] = 0;
        for (int i = 2; i < n; i++) {
            if (!strcmp(w[i], "trusted=yes")) s.trusted = 1;
            else if (!strcmp(w[i], "trusted=no")) s.trusted = 0;
            else if (str_starts(w[i], "key=")) { free(s.key); s.key = xstrdup(w[i] + 4); }
            else if (str_starts(w[i], "auth=")) { free(s.auth); s.auth = xstrdup(w[i] + 5); }
            else pkg_warn("%s:%d: unknown option '%s'", logical, line, w[i]);
        }
        s.id = source_id(s.url);
        s.origin = xstrdup(logical);
        s.line = line;
        int dup = 0;
        for (size_t i = 0; i < nsrc; i++) if (!strcmp(srcs[i].id, s.id)) dup = 1;
        if (dup) { pkg_warn("%s:%d: %s is listed twice; using the first", logical, line, s.url); free(s.url); free(s.id); free(s.key); free(s.auth); free(s.origin); continue; }
        srcs = xrealloc(srcs, (nsrc + 1) * sizeof *srcs);
        srcs[nsrc++] = s;
    }
    free(text);
}

static void load_sources(void) {
    parse_sources_file(PKG_ETC "/sources.list");
    char *d = rp(PKG_ETC "/sources.list.d");
    DIR *dir = opendir(d);
    free(d);
    if (!dir) return;
    struct strlist names = { 0, 0, 0 };
    struct dirent *de;
    while ((de = readdir(dir))) if (str_ends(de->d_name, ".list") && de->d_name[0] != '.') sl_add(&names, de->d_name);
    closedir(dir);
    sl_sort(&names);
    for (size_t i = 0; i < names.n; i++) {
        char *l = xasprintf("%s/sources.list.d/%s", PKG_ETC, names.v[i]);
        parse_sources_file(l);
        free(l);
    }
    sl_free(&names);
}

/* ---- trusted keys ---------------------------------------------------------------------------- */

static int safe_owner(const struct stat *st) {
    if (st->st_uid == 0) return 1;
    return opt_root && st->st_uid == geteuid();   /* a --root tree owned by the caller */
}

static size_t load_keys(struct pubkey **out, const char *only) {
    *out = 0;
    char *d = rp(PKG_ETC "/keys");
    struct stat st;
    if (stat(d, &st) < 0) { free(d); return 0; }
    if (!safe_owner(&st) || (st.st_mode & 022)) {
        pkg_err("%s/keys must be owned by root and writable only by root: ignoring every key in it", PKG_ETC);
        free(d);
        return 0;
    }
    DIR *dir = opendir(d);
    if (!dir) { free(d); return 0; }
    size_t n = 0;
    struct dirent *de;
    while ((de = readdir(dir))) {
        if (!str_ends(de->d_name, ".pub") || de->d_name[0] == '.') continue;
        if (only) { char *want = xasprintf("%s.pub", only); int m = !strcmp(want, de->d_name); free(want); if (!m) continue; }
        char *f = path_join(d, de->d_name);
        if (lstat(f, &st) < 0 || !S_ISREG(st.st_mode) || !safe_owner(&st) || (st.st_mode & 022)) {
            pkg_warn("ignoring key %s: it must be a regular file owned and writable only by root", de->d_name);
            free(f);
            continue;
        }
        struct pubkey k;
        char err[200];
        if (key_read_public(f, &k, err, sizeof err) < 0) { pkg_warn("ignoring %s", err); free(f); continue; }
        free(f);
        *out = xrealloc(*out, (n + 1) * sizeof **out);
        (*out)[n++] = k;
    }
    closedir(dir);
    free(d);
    return n;
}

static void free_keys(struct pubkey *k, size_t n) {
    for (size_t i = 0; i < n; i++) { free(k[i].comment); free(k[i].file); }
    free(k);
}

/* ---- HTTP Basic credentials ([auth=NAME]) ------------------------------------------------- */

/* The "user:password" for source s from /etc/pkg/auth/NAME, read once. The file must be a
 * regular file owned by root (or, with --root, by the caller) that only its owner can read
 * or write (mode 0600 or 0400), in a directory only root can write. Returns 0 (s->cred set,
 * or no auth= at all) or -1 with a message printed. */
static int load_cred(struct source *s) {
    if (!s->auth || s->cred) return 0;
    if (strncasecmp(s->url, "http://", 7)) {
        pkg_err("%s: auth=%s applies only to http:// sources", s->url, s->auth);
        return -1;
    }
    const char *n = s->auth;
    if (!*n || n[0] == '.' || strchr(n, '/')) {
        pkg_err("%s: auth=%s: give the name of a file in %s/auth (no '/')", s->url, n, PKG_ETC);
        return -1;
    }
    char *dl = xasprintf("%s/auth", PKG_ETC), *fl = xasprintf("%s/auth/%s", PKG_ETC, n);
    char *d = rp(dl), *f = rp(fl);
    struct stat st;
    int r = -1;
    if (lstat(f, &st) < 0) {
        if (errno == ENOENT)
            pkg_err("%s: the password file %s does not exist: create it as root with one line "
                    "'user:password' and mode 0600 (see sources.list(5))", s->url, fl);
        else pkg_err("%s: %s: %s", s->url, fl, strerror(errno));
        goto out;
    }
    if (!S_ISREG(st.st_mode) || !safe_owner(&st)) {
        pkg_err("%s: %s must be a regular file owned by root: refused", s->url, fl);
        goto out;
    }
    if (st.st_mode & 077) {
        pkg_err("%s: %s is mode %04o: a password file must be readable only by root "
                "(sudo chmod 600 %s): refused", s->url, fl, (unsigned)(st.st_mode & 07777), fl);
        goto out;
    }
    struct stat dst;
    if (stat(d, &dst) < 0 || !safe_owner(&dst) || (dst.st_mode & 022)) {
        pkg_err("%s: %s must be a directory owned by root and writable only by root: refused", s->url, dl);
        goto out;
    }
    char *text;
    if (read_file(f, &text, 0) < 0) { pkg_err("%s: %s: %s", s->url, fl, strerror(errno)); goto out; }
    char *nl = strpbrk(text, "\r\n");
    if (nl) *nl = 0;
    char *colon = strchr(text, ':');
    int okc = colon && colon != text;
    for (char *c = text; okc && *c; c++) if ((unsigned char)*c < ' ' || *c == 0x7f) okc = 0;
    if (!okc) {
        pkg_err("%s: %s: expected one line 'user:password'", s->url, fl);
        memset(text, 0, strlen(text));
        free(text);
        goto out;
    }
    s->cred = text;
    r = 0;
out:
    free(dl); free(fl); free(d); free(f);
    return r;
}

/* ---- indexes ---------------------------------------------------------------------------------- */

static char *list_path(const struct source *s, const char *file) {
    char *l = xasprintf("%s/%s/%s", PKG_LISTS, s->id, file);
    char *p = rp(l);
    free(l);
    return p;
}

/* Verify index text against the source's keys. 0 ok (or trusted=yes), -1 refused. */
static int check_signature(const struct source *s, const char *text, size_t len, const char *sig, int loud) {
    if (s->trusted) {
        if (loud) {
            fprintf(stderr, "\n*** WARNING: %s is marked [trusted=yes]: its index is NOT authenticated.\n"
                            "*** Anyone who can change that repository or the network path to it can make\n"
                            "*** this system install anything. Use this only for local experiments.\n\n", s->url);
        }
        return 0;
    }
    if (!sig) { pkg_err("%s: the index is not signed (no INDEX.sig): refused", s->url); return -1; }
    struct pubkey *keys;
    size_t nk = load_keys(&keys, s->key);
    if (!nk) {
        pkg_err("%s: no trusted keys%s%s%s in %s/keys: refused", s->url, s->key ? " named '" : "",
                s->key ? s->key : "", s->key ? "'" : "", PKG_ETC);
        return -1;
    }
    char err[300];
    int k = sig_verify(text, len, sig, keys, nk, err, sizeof err);
    if (k < 0) pkg_err("%s: %s: refused", s->url, err);
    else if (loud) pkg_note("%s: good signature from key %s (%s)", s->url, keys[k].id, keys[k].comment);
    free_keys(keys, nk);
    return k < 0 ? -1 : 0;
}

static struct index *ixs;     /* one per source; ixs[i].n == 0 if none */

static void load_indexes(int quiet) {
    ixs = xcalloc(nsrc ? nsrc : 1, sizeof *ixs);
    int missing = 0;
    for (size_t i = 0; i < nsrc; i++) {
        char *ip = list_path(&srcs[i], "INDEX"), *sp = list_path(&srcs[i], "INDEX.sig");
        char *text = 0, *sig = 0;
        size_t len = 0;
        if (read_file(ip, &text, &len) < 0) { missing++; free(ip); free(sp); continue; }
        if (read_file(sp, &sig, 0) < 0) sig = 0;
        char err[300];
        if (check_signature(&srcs[i], text, len, sig, 0) == 0 &&
            index_parse(text, &ixs[i], (int)i, err, sizeof err) < 0)
            pkg_err("%s: stored index: %s", srcs[i].url, err);
        free(text); free(sig); free(ip); free(sp);
    }
    if (missing && !quiet) pkg_warn("%d source%s never updated: run 'pkg update'", missing, missing == 1 ? "" : "s");
}

static struct pkginfo *avail_all(size_t *n) {
    size_t t = 0;
    for (size_t i = 0; i < nsrc; i++) t += ixs[i].n;
    struct pkginfo *v = xcalloc(t ? t : 1, sizeof *v);
    t = 0;
    for (size_t i = 0; i < nsrc; i++)
        for (size_t k = 0; k < ixs[i].n; k++) v[t++] = ixs[i].pkgs[k];   /* shallow: owned by ixs */
    *n = t;
    return v;
}

static const struct pkginfo *candidate(const struct pkginfo *av, size_t n, const char *name) {
    const struct pkginfo *b = 0;
    for (size_t i = 0; i < n; i++)
        if (!strcmp(av[i].name, name) && (!b || ver_cmp(av[i].version, b->version) > 0)) b = &av[i];
    return b;
}

/* ---- held packages (/etc/pkg/hold) -------------------------------------------------------- */

/* One package name per line, optionally followed by the reason shown to whoever tries to
 * change it ('#' starts a comment). pkg upgrade keeps a held package at its installed
 * version; install, reinstall and remove refuse it. Disk images built by the lab workflow
 * (make fsimage / make run) hold the kernel, the boot loader and the lab programs: they are
 * built from the student's own code, and the repository's copies would replace it. */
struct hold { char *name, *why; };
static struct hold *holds;
static size_t nholds;

static void load_holds(void) {
    char *p = rp(PKG_ETC "/hold"), *text;
    if (read_file(p, &text, 0) < 0) { free(p); return; }
    free(p);
    char *t = text;
    for (char *l = strsep(&t, "\n"); l; l = strsep(&t, "\n")) {
        char *c = strchr(l, '#');
        if (c) *c = 0;
        l = str_trim(l);
        if (!*l) continue;
        char *sp = l;
        while (*sp && *sp != ' ' && *sp != '\t') sp++;
        char *why = *sp ? str_trim(sp + 1) : sp;
        *sp = 0;
        holds = xrealloc(holds, (nholds + 1) * sizeof *holds);
        holds[nholds].name = xstrdup(l);
        holds[nholds].why = xstrdup(why);
        nholds++;
    }
    free(text);
}

/* The reason a package is held ("" if none was given), or NULL if it is not held. */
static const char *held(const char *name) {
    for (size_t i = 0; i < nholds; i++) if (!strcmp(holds[i].name, name)) return holds[i].why;
    return 0;
}

static void held_message(const char *names, const char *why) {
    printf("pkg: not changing %s (held in %s/hold)%s%s\n", names, PKG_ETC, *why ? ": " : "", why);
}

/* ---- locking and privilege ----------------------------------------------------------------- */

static void need_root(void) {
    if (opt_root || geteuid() == 0) return;
    pkg_err("you must be root to change the system (are you root? try: sudo pkg ...)");
    exit(1);
}

static void unlock(void) {
    if (lock_fd >= 0) { close(lock_fd); unlink(lock_path); lock_fd = -1; }
}

static void lock_or_die(void) {
    char *d = rp(PKG_DB_DIR);
    if (mkdir_p(d, 0755) < 0) pkg_die("%s: %s", PKG_DB_DIR, strerror(errno));
    free(d);
    lock_path = rp(PKG_LOCK);
    for (int tries = 0; tries < 2; tries++) {
        lock_fd = open(lock_path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
        if (lock_fd >= 0) {
            char pid[32];
            snprintf(pid, sizeof pid, "%d\n", (int)getpid());
            write_all(lock_fd, pid, strlen(pid));
            atexit(unlock);
            return;
        }
        if (errno != EEXIST) pkg_die("%s: %s", PKG_LOCK, strerror(errno));
        char *text;
        long other = 0;
        if (read_file(lock_path, &text, 0) == 0) { other = strtol(text, 0, 10); free(text); }
        if (other > 0 && (kill((pid_t)other, 0) == 0 || errno == EPERM))
            pkg_die("another pkg (process %ld) is running; wait for it to finish", other);
        pkg_warn("removing a stale lock left by process %ld", other);
        unlink(lock_path);
    }
    pkg_die("cannot take the lock %s", PKG_LOCK);
}

static void on_signal(int sig) { (void)sig; pkg_interrupted = 1; }

static struct txn_opts topts(void) { struct txn_opts o = { !opt_noscripts }; return o; }

/* Lock, recover an interrupted transaction, configure leftovers. */
static void begin_change(struct db *db) {
    need_root();
    lock_or_die();
    int r = txn_recover();
    if (r < 0) exit(1);
    /* downloads an interrupted run left behind (we hold the lock: nobody else downloads) */
    char *cd = rp(PKG_CACHE);
    DIR *dir = opendir(cd);
    if (dir) {
        struct dirent *de;
        while ((de = readdir(dir)))
            if (str_ends(de->d_name, ".part")) { char *f = path_join(cd, de->d_name); unlink(f); free(f); }
        closedir(dir);
    }
    free(cd);
    char err[300];
    if (db_load(db, err, sizeof err) < 0) pkg_die("%s: %s", PKG_DB_FILE, err);
    int pending = 0;
    for (size_t i = 0; i < db->n; i++) pending |= db->pkgs[i].unconfigured;
    if (pending) {
        printf("pkg: configuring packages left unconfigured by an earlier run...\n");
        struct txn_opts o = topts();
        txn_configure_pending(db, &o);
    }
}

static void load_db_ro(struct db *db) {
    char err[300];
    if (db_load(db, err, sizeof err) < 0) pkg_die("%s: %s", PKG_DB_FILE, err);
    char *j = rp(PKG_JOURNAL);
    struct stat st;
    if (stat(j, &st) == 0)
        pkg_warn("an interrupted transaction is pending; run 'sudo pkg recover' to finish it");
    free(j);
}

/* ---- update ------------------------------------------------------------------------------- */

static int cmd_update(void) {
    struct db db;
    begin_change(&db);
    db_free(&db);
    if (!nsrc) { pkg_err("no sources: add one to %s/sources.list or use 'pkg add-repo'", PKG_ETC); return 1; }
    int bad = 0;
    for (size_t i = 0; i < nsrc && !pkg_interrupted; i++) {
        struct source *s = &srcs[i];
        char *dir = xasprintf("%s/%s", PKG_LISTS, s->id), *dp = rp(dir);
        free(dir);
        if (mkdir_p(dp, 0755) < 0) { pkg_err("%s: %s", dp, strerror(errno)); free(dp); bad = 1; continue; }
        char *ni = path_join(dp, "INDEX.new"), *ns = path_join(dp, "INDEX.sig.new");
        char *ci = path_join(dp, "INDEX"), *cs = path_join(dp, "INDEX.sig"), *hw = path_join(dp, "serial");
        char err[300];
        char *text = 0, *sig = 0, *old = 0;
        size_t len = 0;
        struct index ix;
        memset(&ix, 0, sizeof ix);
        unlink(ns);
        printf("Get: %s INDEX\n", s->url);
        fflush(stdout);
        if (load_cred(s) < 0) { bad = 1; goto next; }
        if (fetch_file(s->url, "INDEX", ni, 64u << 20, s->cred, err, sizeof err) < 0) { pkg_err("%s: %s", s->url, err); bad = 1; goto next; }
        if (fetch_file(s->url, "INDEX.sig", ns, 4096, s->cred, err, sizeof err) < 0) {
            if (!s->trusted) { pkg_err("%s: INDEX.sig: %s", s->url, err); bad = 1; goto next; }
        }
        if (read_file(ni, &text, &len) < 0) { pkg_err("%s: %s", ni, strerror(errno)); bad = 1; goto next; }
        if (read_file(ns, &sig, 0) < 0) sig = 0;
        if (check_signature(s, text, len, sig, 1) < 0) { bad = 1; goto next; }
        if (index_parse(text, &ix, (int)i, err, sizeof err) < 0) { pkg_err("%s: bad index: %s", s->url, err); bad = 1; goto next; }
        /* rollback / replay protection */
        {
            uint64_t seen = 0;
            char *hwt;
            if (read_file(hw, &hwt, 0) == 0) { parse_u64(str_trim(hwt), &seen); free(hwt); }
            size_t oldlen = 0;
            if (read_file(ci, &old, &oldlen) < 0) old = 0;
            if (ix.serial < seen) {
                pkg_err("%s: the index has serial %lu but serial %lu was seen before: refusing an older "
                        "index (replay or rollback attack, or a misconfigured mirror)", s->url,
                        (unsigned long)ix.serial, (unsigned long)seen);
                bad = 1;
                goto next;
            }
            if (ix.serial == seen && old && (oldlen != len || memcmp(old, text, len))) {
                pkg_err("%s: the index changed but its serial (%lu) did not: refused", s->url, (unsigned long)seen);
                bad = 1;
                goto next;
            }
            time_t now = time(0);
            if (ix.valid_until && (uint64_t)now > ix.valid_until) {
                pkg_err("%s: the index expired (Valid-Until %lu, now %lu): refusing stale data; "
                        "check the clock or ask the repository to re-sign", s->url,
                        (unsigned long)ix.valid_until, (unsigned long)now);
                bad = 1;
                goto next;
            }
            if (ix.serial == seen && old) {
                printf("Hit: %s (serial %lu, %lu packages, unchanged)\n", s->url, (unsigned long)ix.serial, (unsigned long)ix.n);
                unlink(ni);
                unlink(ns);
                goto next;
            }
        }
        if (sig) { if (rename(ns, cs) < 0) { pkg_err("%s: %s", cs, strerror(errno)); bad = 1; goto next; } }
        else unlink(cs);
        if (rename(ni, ci) < 0) { pkg_err("%s: %s", ci, strerror(errno)); bad = 1; goto next; }
        fsync_dir_of(ci);
        {
            char sbuf[32];
            snprintf(sbuf, sizeof sbuf, "%lu\n", (unsigned long)ix.serial);
            if (write_file_atomic(hw, sbuf, strlen(sbuf), 0644) < 0) pkg_warn("%s: %s", hw, strerror(errno));
        }
        printf("Got: %s (serial %lu, %lu packages%s)\n", s->url, (unsigned long)ix.serial, (unsigned long)ix.n,
               s->trusted ? ", NOT AUTHENTICATED" : ", signature OK");
    next:
        unlink(ni);
        unlink(ns);
        index_free(&ix);
        free(text); free(sig); free(old);
        free(ni); free(ns); free(ci); free(cs); free(hw); free(dp);
    }
    if (pkg_interrupted) { pkg_err("interrupted"); return 1; }
    load_indexes(1);
    size_t na;
    struct pkginfo *av = avail_all(&na);
    struct db d2;
    char err[300];
    if (db_load(&d2, err, sizeof err) == 0) {
        int up = 0;
        for (size_t i = 0; i < d2.n; i++) {
            const struct pkginfo *c = candidate(av, na, d2.pkgs[i].name);
            if (c && ver_cmp(c->version, d2.pkgs[i].version) > 0) up++;
        }
        if (up) printf("%d package%s can be upgraded: run 'pkg list --upgradable' to see %s.\n", up, up == 1 ? "" : "s", up == 1 ? "it" : "them");
        else printf("All packages are up to date.\n");
        db_free(&d2);
    }
    free(av);
    return bad;
}

/* ---- transactions -------------------------------------------------------------------------- */

static char *cache_name(const struct pkginfo *p) {
    struct buf b = { 0 };
    buf_printf(&b, "%s/%s_", PKG_CACHE, p->name);
    for (const char *v = p->version; *v; v++) { if (*v == ':') buf_puts(&b, "%3a"); else buf_add(&b, v, 1); }
    buf_printf(&b, "_%s.k36pkg", p->arch);
    char *l = buf_cstr(&b);
    char *r = rp(l);
    free(l);
    return r;
}

static int verify_archive(const char *path, const struct pkginfo *p, char *err, size_t errlen) {
    uint8_t h[32];
    uint64_t size;
    if (sha256_file(path, h, &size) < 0) { snprintf(err, errlen, "%s: %s", path, strerror(errno)); return -1; }
    if (size != p->size) { snprintf(err, errlen, "%s %s: size %lu, the index says %lu", p->name, p->version, (unsigned long)size, (unsigned long)p->size); return -1; }
    if (memcmp(h, p->sha256, 32)) { snprintf(err, errlen, "%s %s: SHA-256 does not match the signed index: the package was corrupted or tampered with", p->name, p->version); return -1; }
    return 0;
}

static int confirm(void) {
    if (opt_yes) return 1;
    printf("Do you want to continue? [Y/n] ");
    fflush(stdout);
    char line[64];
    if (!fgets(line, sizeof line, stdin)) { printf("\nAbort.\n"); return 0; }
    char *t = str_trim(line);
    if (!*t || !strcasecmp(t, "y") || !strcasecmp(t, "yes")) return 1;
    printf("Abort.\n");
    return 0;
}

static void print_group(const struct plan *pl, int act, const char *title) {
    int n = 0;
    for (size_t i = 0; i < pl->n; i++) n += pl->a[i].act == act;
    if (!n) return;
    printf("%s (%d):\n", title, n);
    for (size_t i = 0; i < pl->n; i++) {
        const struct action *a = &pl->a[i];
        if (a->act != act) continue;
        if (act == ACT_UPGRADE || act == ACT_DOWNGRADE) printf("  %s %s -> %s\n", a->name, a->from->version, a->to->version);
        else if (act == ACT_REMOVE) printf("  %s %s\n", a->name, a->from->version);
        else printf("  %s %s%s\n", a->name, a->to->version, act == ACT_INSTALL && !a->manual ? " (dependency)" : "");
    }
}

/* asked: the package names the user typed (may be NULL). */
static int run_plan(struct db *db, struct plan *pl, int quiet_if_nothing, const struct strlist *asked) {
    int changes = 0, flags = 0;
    for (size_t i = 0; i < pl->n; i++) {
        if (pl->a[i].act != ACT_KEEP) changes++;
        else if (pl->a[i].from && pl->a[i].manual != pl->a[i].from->manual) flags++;
    }
    if (!changes) {
        if (flags) {
            for (size_t i = 0; i < pl->n; i++) {
                struct pkginfo *p = db_find(db, pl->a[i].name);
                if (p && pl->a[i].act == ACT_KEEP) {
                    if (!p->manual && pl->a[i].manual) printf("%s set to manually installed.\n", p->name);
                    p->manual = pl->a[i].manual;
                }
            }
            if (txn_write_db(db) < 0) return 1;
        }
        if (!quiet_if_nothing) printf("Nothing to do: 0 upgraded, 0 newly installed, 0 to remove.\n");
        return 0;
    }
    /* essential packages */
    /* Name the package the user asked for first: removing sh also removes init, which depends
     * on it, but the answer to "pkg remove sh" is "sh is essential". Pass 0 looks only at the
     * names typed, pass 1 at everything the plan removes. */
    for (int pass = 0; pass < 2; pass++)
        for (size_t i = 0; i < pl->n; i++) {
            const struct action *a = &pl->a[i];
            const char *ess = a->from ? st_get(&a->from->ctl, "Essential") : 0;
            if (a->act != ACT_REMOVE || !ess || strcasecmp(ess, "yes") || opt_force_essential) continue;
            int typed = 0;
            for (size_t k = 0; asked && k < asked->n; k++) typed |= !strcmp(asked->v[k], a->name);
            if (pass == 0 && !typed) continue;
            pkg_err("%s is essential for the system to work: refusing to remove it "
                    "(--force-remove-essential overrides this)", a->name);
            return 1;
        }
    print_group(pl, ACT_UPGRADE, "The following packages will be upgraded");
    print_group(pl, ACT_INSTALL, "The following NEW packages will be installed");
    print_group(pl, ACT_REINSTALL, "The following packages will be reinstalled");
    print_group(pl, ACT_DOWNGRADE, "The following packages will be DOWNGRADED");
    print_group(pl, ACT_REMOVE, "The following packages will be REMOVED");
    int unauth = 0;
    uint64_t need = 0;
    int64_t delta = 0;
    char **arch = xcalloc(pl->n ? pl->n : 1, sizeof *arch);
    for (size_t i = 0; i < pl->n; i++) {
        const struct action *a = &pl->a[i];
        if (a->from && a->act != ACT_KEEP) delta -= (int64_t)a->from->installed_size;
        if (a->to && a->act != ACT_KEEP) delta += (int64_t)a->to->installed_size;
        if (!a->to || a->act == ACT_KEEP || a->act == ACT_REMOVE) continue;
        if (a->to->source >= 0 && srcs[a->to->source].trusted) unauth++;
        if (a->to->source == -2) { arch[i] = xstrdup(a->to->filename); continue; }
        arch[i] = cache_name(a->to);
        char err[300];
        if (verify_archive(arch[i], a->to, err, sizeof err) < 0) need += a->to->size;
    }
    char h1[32], h2[32];
    int nup = 0, nnew = 0, nrm = 0;
    for (size_t i = 0; i < pl->n; i++) {
        int k = pl->a[i].act;
        nup += k == ACT_UPGRADE || k == ACT_DOWNGRADE || k == ACT_REINSTALL;
        nnew += k == ACT_INSTALL;
        nrm += k == ACT_REMOVE;
    }
    printf("%d upgraded, %d newly installed, %d to remove.\n", nup, nnew, nrm);
    printf("Need to get %s of archives. After this operation, %s of disk space will be %s.\n",
           human_size(need, h1), human_size((uint64_t)(delta < 0 ? -delta : delta), h2), delta < 0 ? "freed" : "used");
    if (unauth)
        fprintf(stderr, "*** WARNING: %d package%s come%s from a source marked [trusted=yes] and cannot be authenticated.\n",
                unauth, unauth == 1 ? "" : "s", unauth == 1 ? "s" : "");
    int rc = 1;
    if (!confirm()) goto out;
    /* download and verify */
    {
        char *cdir = rp(PKG_CACHE);
        if (mkdir_p(cdir, 0755) < 0) { pkg_err("%s: %s", PKG_CACHE, strerror(errno)); free(cdir); goto out; }
        free(cdir);
    }
    for (size_t i = 0; i < pl->n; i++) {
        const struct action *a = &pl->a[i];
        if (!arch[i] || a->to->source == -2) continue;
        char err[300];
        if (verify_archive(arch[i], a->to, err, sizeof err) == 0) continue;
        if (pkg_interrupted) { pkg_err("interrupted"); goto out; }
        struct source *s = &srcs[a->to->source];
        printf("Get: %s %s %s [%lu bytes]\n", s->url, a->name, a->to->version, (unsigned long)a->to->size);
        fflush(stdout);
        if (load_cred(s) < 0) goto out;
        if (fetch_file(s->url, a->to->filename, arch[i], a->to->size, s->cred, err, sizeof err) < 0) {
            pkg_err("download failed: %s", err);
            goto out;
        }
        if (verify_archive(arch[i], a->to, err, sizeof err) < 0) {
            pkg_err("%s", err);
            unlink(arch[i]);
            goto out;
        }
    }
    struct txn_opts o = topts();
    rc = txn_execute(db, pl, arch, &o) < 0 ? 1 : 0;
out:
    for (size_t i = 0; i < pl->n; i++) free(arch[i]);
    free(arch);
    return rc;
}

/* A local .k36pkg file named on the command line: read it and make it a candidate. */
static int add_local_package(const char *path, struct pkginfo **extra, size_t *nextra, struct strlist *names) {
    struct pkginfo p;
    char err[300];
    if (pkg_read_all(path, &p, 0, 0, err, sizeof err) < 0) { pkg_err("%s", err); return -1; }
    for (size_t i = 0; i < p.nfiles; i++) fentry_free(&p.files[i]);
    free(p.files);
    p.files = 0; p.nfiles = 0;
    uint64_t size;
    if (sha256_file(path, p.sha256, &size) < 0) { pkg_err("%s: %s", path, strerror(errno)); return -1; }
    p.size = size;
    p.filename = absolute_path(path);
    p.source = -2;
    *extra = xrealloc(*extra, (*nextra + 1) * sizeof **extra);
    (*extra)[(*nextra)++] = p;
    sl_add_owned(names, xasprintf("%s=%s", p.name, p.version));
    return 0;
}

static int cmd_change(int argc, char **argv, int kind) {
    struct db db;
    begin_change(&db);
    load_indexes(0);
    load_holds();
    size_t na;
    struct pkginfo *av = avail_all(&na);
    struct pkginfo *extra = 0;
    size_t nextra = 0;
    struct solver_req req;
    memset(&req, 0, sizeof req);
    req.reinstall = opt_reinstall;
    if (kind == 'u') req.upgrade_all = 1;
    for (int i = 0; i < argc; i++) {
        if (kind == 'r') sl_add(&req.remove, argv[i]);
        else if (str_ends(argv[i], ".k36pkg")) { if (add_local_package(argv[i], &extra, &nextra, &req.install) < 0) return 1; }
        else sl_add(&req.install, argv[i]);
    }
    if (nextra) {
        /* local files go first: on equal versions they win */
        struct pkginfo *all = xcalloc(na + nextra, sizeof *all);
        memcpy(all, extra, nextra * sizeof *all);
        memcpy(all + nextra, av, na * sizeof *all);
        free(av);
        av = all;
        na += nextra;
    }
    /* held packages: refuse to touch one by name; upgrade sees only their installed version */
    for (int pass = 0; pass < 2; pass++) {
        const struct strlist *l = pass ? &req.remove : &req.install;
        for (size_t i = 0; i < l->n; i++) {
            char *n = xstrdup(l->v[i]), *eq = strchr(n, '=');
            if (eq) *eq = 0;
            const char *why = held(n);
            if (why) {
                held_message(n, why);
                pkg_err("%s is held: nothing was changed (delete its line in %s/hold to allow this)", n, PKG_ETC);
                free(n);
                return 1;
            }
            free(n);
        }
    }
    if (kind == 'u' && nholds) {
        size_t k = 0;
        for (size_t i = 0; i < na; i++) {
            const struct pkginfo *inst = db_find(&db, av[i].name);
            if (held(av[i].name) && inst && ver_cmp(av[i].version, inst->version)) continue;
            av[k++] = av[i];
        }
        na = k;
        for (size_t i = 0; i < nholds; i++) {
            /* one line per distinct reason, naming every held package with a newer version */
            int first = 1;
            for (size_t j = 0; j < i; j++) if (!strcmp(holds[j].why, holds[i].why)) first = 0;
            if (!first) continue;
            struct buf names = { 0 };
            size_t nav;
            struct pkginfo *all = avail_all(&nav);
            for (size_t j = i; j < nholds; j++) {
                if (strcmp(holds[j].why, holds[i].why)) continue;
                const struct pkginfo *inst = db_find(&db, holds[j].name), *c = candidate(all, nav, holds[j].name);
                if (!inst || !c || ver_cmp(c->version, inst->version) <= 0) continue;
                buf_printf(&names, "%s%s %s (%s available)", names.n ? ", " : "", inst->name, inst->version, c->version);
            }
            free(all);
            if (names.n) held_message(buf_cstr(&names), holds[i].why);
            buf_free(&names);
        }
    }
    printf("Reading package lists... Building dependency tree... ");
    struct plan pl;
    struct buf err = { 0 };
    if (solve(&db, av, na, &req, &pl, &err) < 0) {
        printf("failed.\n");
        fputs(buf_cstr(&err), stderr);
        pkg_err("unable to resolve dependencies; nothing was changed");
        buf_free(&err);
        return 1;
    }
    printf("done.\n");
    buf_free(&err);
    for (size_t i = 0; i < pl.n; i++)
        if (pl.a[i].act != ACT_KEEP && held(pl.a[i].name)) {
            held_message(pl.a[i].name, held(pl.a[i].name));
            pkg_err("the changes would %s the held package %s: nothing was changed",
                    pl.a[i].act == ACT_REMOVE ? "remove" : "replace", pl.a[i].name);
            plan_free(&pl);
            return 1;
        }
    if (kind != 'u')
        for (size_t i = 0; i < pl.n; i++)
            if (pl.a[i].act == ACT_KEEP && pl.a[i].from) {
                for (size_t k = 0; k < req.install.n; k++) {
                    size_t l = strlen(pl.a[i].name);
                    if (!strncmp(req.install.v[k], pl.a[i].name, l) && (!req.install.v[k][l] || req.install.v[k][l] == '='))
                        printf("%s is already the newest version (%s).\n", pl.a[i].name, pl.a[i].from->version);
                }
            }
    int rc = run_plan(&db, &pl, 0, kind == 'r' ? &req.remove : NULL);
    plan_free(&pl);
    free(av);
    for (size_t i = 0; i < nextra; i++) pkginfo_free(&extra[i]);
    free(extra);
    sl_free(&req.install);
    sl_free(&req.remove);
    db_free(&db);
    return rc;
}

/* ---- queries ---------------------------------------------------------------------------------- */

static int cmd_list(int argc, char **argv) {
    int inst = 0, upg = 0;
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--installed")) inst = 1;
        else if (!strcmp(argv[i], "--upgradable")) upg = 1;
        else { pkg_err("list: unknown option %s", argv[i]); return 2; }
    }
    struct db db;
    load_db_ro(&db);
    load_indexes(1);
    load_holds();
    size_t na;
    struct pkginfo *av = avail_all(&na);
    struct strlist names = { 0, 0, 0 };
    for (size_t i = 0; i < db.n; i++) sl_add(&names, db.pkgs[i].name);
    if (!inst && !upg) for (size_t i = 0; i < na; i++) if (!sl_has(&names, av[i].name)) sl_add(&names, av[i].name);
    sl_sort(&names);
    for (size_t i = 0; i < names.n; i++) {
        const struct pkginfo *p = db_find(&db, names.v[i]), *c = candidate(av, na, names.v[i]);
        int up = p && c && ver_cmp(c->version, p->version) > 0;
        if (upg && !up) continue;
        if (p) {
            printf("%-16s %-14s [installed%s%s%s%s%s]\n", p->name, p->version, p->manual ? "" : ",automatic",
                   p->unconfigured ? ",unconfigured" : "", held(p->name) ? ",held" : "",
                   up ? ", upgradable to " : "", up ? c->version : "");
        } else printf("%-16s %-14s\n", c->name, c->version);
    }
    sl_free(&names);
    free(av);
    db_free(&db);
    return 0;
}

static int cmd_search(int argc, char **argv) {
    if (argc < 1) { pkg_err("usage: pkg search WORD"); return 2; }
    struct db db;
    load_db_ro(&db);
    load_indexes(0);
    size_t na;
    struct pkginfo *av = avail_all(&na);
    struct strlist seen = { 0, 0, 0 };
    int found = 0;
    for (int pass = 0; pass < 2; pass++) {
        size_t n = pass ? db.n : na;
        for (size_t i = 0; i < n; i++) {
            const struct pkginfo *p = pass ? &db.pkgs[i] : candidate(av, na, av[i].name);
            if (sl_has(&seen, p->name)) continue;
            int match = 1;
            for (int k = 0; k < argc && match; k++) {
                char *lname = xstrdup(p->name), *ldesc = xstrdup(p->description), *w = xstrdup(argv[k]);
                for (char *c = ldesc; *c; c++) if (*c >= 'A' && *c <= 'Z') *c += 32;
                for (char *c = w; *c; c++) if (*c >= 'A' && *c <= 'Z') *c += 32;
                match = strstr(lname, w) || strstr(ldesc, w);
                free(lname); free(ldesc); free(w);
            }
            if (!match) continue;
            sl_add(&seen, p->name);
            const struct pkginfo *ip = db_find(&db, p->name);
            const char *nl = strchr(p->description, '\n');
            printf("%s %s%s\n  %.*s\n", p->name, p->version, ip ? " [installed]" : "",
                   nl ? (int)(nl - p->description) : (int)strlen(p->description), p->description);
            found++;
        }
    }
    sl_free(&seen);
    free(av);
    db_free(&db);
    return found ? 0 : 1;
}

static void print_info(const struct pkginfo *p, const char *state) {
    for (size_t i = 0; i < p->ctl.n; i++) {
        const char *k = p->ctl.f[i].key;
        if (!strcasecmp(k, "Status") || !strcasecmp(k, "Reason")) continue;
        struct stanza one = { 0, 0, 0 };
        st_set(&one, k, p->ctl.f[i].val);
        struct buf b = { 0 };
        st_write(&one, &b);
        fputs(buf_cstr(&b), stdout);
        buf_free(&b);
        st_free(&one);
    }
    printf("State: %s\n", state);
}

static int cmd_info(int argc, char **argv) {
    if (argc < 1) { pkg_err("usage: pkg info NAME..."); return 2; }
    struct db db;
    load_db_ro(&db);
    load_indexes(1);
    size_t na;
    struct pkginfo *av = avail_all(&na);
    int rc = 0;
    for (int i = 0; i < argc; i++) {
        const struct pkginfo *p = db_find(&db, argv[i]), *c = candidate(av, na, argv[i]);
        if (i) printf("\n");
        if (p) {
            char st[200];
            snprintf(st, sizeof st, "installed (%s%s), %lu files", p->manual ? "manual" : "automatic",
                     p->unconfigured ? ", NOT configured" : "", (unsigned long)p->nfiles);
            print_info(p, st);
            if (c && ver_cmp(c->version, p->version) > 0) printf("Candidate: %s (from %s)\n", c->version, srcs[c->source].url);
        } else if (c) {
            char st[300];
            snprintf(st, sizeof st, "not installed; available from %s", srcs[c->source].url);
            print_info(c, st);
        } else { pkg_err("%s: no such package", argv[i]); rc = 1; }
    }
    free(av);
    db_free(&db);
    return rc;
}

static int cmd_files(int argc, char **argv) {
    if (argc != 1) { pkg_err("usage: pkg files NAME"); return 2; }
    struct db db;
    load_db_ro(&db);
    const struct pkginfo *p = db_find(&db, argv[0]);
    if (!p) { pkg_err("%s is not installed (pkg files lists installed packages only)", argv[0]); db_free(&db); return 1; }
    for (size_t i = 0; i < p->nfiles; i++) {
        const struct fentry *e = &p->files[i];
        if (e->type == FT_LINK) printf("%s -> %s\n", e->path, e->target);
        else printf("%s%s\n", e->path, e->conffile ? "  (configuration file)" : "");
    }
    db_free(&db);
    return 0;
}

static char *absolute_path(const char *p) {
    char cwd[PKG_PATH_MAX];
    char *a = p[0] == '/' ? xstrdup(p) : xasprintf("%s/%s", getcwd(cwd, sizeof cwd) ? cwd : "/", p);
    /* normalise "//", "/./" and "/../" lexically (no symlink resolution) */
    struct strlist parts = { 0, 0, 0 };
    char *save = 0;
    for (char *w = strtok_r(a, "/", &save); w; w = strtok_r(0, "/", &save)) {
        if (!strcmp(w, ".")) continue;
        if (!strcmp(w, "..")) { if (parts.n) free(parts.v[--parts.n]); continue; }
        sl_add(&parts, w);
    }
    struct buf b = { 0 };
    for (size_t i = 0; i < parts.n; i++) { buf_puts(&b, "/"); buf_puts(&b, parts.v[i]); }
    if (!parts.n) buf_puts(&b, "/");
    sl_free(&parts);
    free(a);
    return buf_cstr(&b);
}

static int cmd_owner(int argc, char **argv) {
    if (argc < 1) { pkg_err("usage: pkg owner PATH..."); return 2; }
    struct db db;
    load_db_ro(&db);
    int rc = 0;
    for (int i = 0; i < argc; i++) {
        char *a = absolute_path(argv[i]);
        int n = 0;
        for (size_t k = 0; k < db.n; k++)
            for (size_t f = 0; f < db.pkgs[k].nfiles; f++)
                if (!strcmp(db.pkgs[k].files[f].path, a)) { printf("%s: %s\n", db.pkgs[k].name, a); n++; }
        if (!n) { printf("%s: not owned by any package\n", a); rc = 1; }
        free(a);
    }
    db_free(&db);
    return rc;
}

static int on_fat(const char *path) {
    /* FAT (the EFI System Partition on /boot) stores no owners, modes or symlinks */
    return str_starts(path, "/boot/") && !*pkg_root;
}

static int cmd_verify(int argc, char **argv) {
    struct db db;
    load_db_ro(&db);
    int bad = 0, checked = 0, skipped = 0, modconf = 0;
    for (size_t k = 0; k < db.n; k++) {
        const struct pkginfo *p = &db.pkgs[k];
        if (argc) { int want = 0; for (int i = 0; i < argc; i++) if (!strcmp(argv[i], p->name)) want = 1; if (!want) continue; }
        for (size_t f = 0; f < p->nfiles; f++) {
            const struct fentry *e = &p->files[f];
            char *rpth = rp(e->path);
            struct stat st;
            checked++;
            if (lstat(rpth, &st) < 0) {
                printf("%s: %s: missing (%s)\n", p->name, e->path, strerror(errno));
                bad++;
                free(rpth);
                continue;
            }
            int fat = on_fat(e->path);
            int tok = (e->type == FT_DIR && S_ISDIR(st.st_mode)) || (e->type == FT_FILE && S_ISREG(st.st_mode)) ||
                      (e->type == FT_LINK && S_ISLNK(st.st_mode));
            if (!tok) { printf("%s: %s: wrong file type\n", p->name, e->path); bad++; free(rpth); continue; }
            if (!fat && e->type != FT_LINK) {
                if ((st.st_mode & 07777) != e->mode) { printf("%s: %s: mode %04o, expected %04o\n", p->name, e->path, (unsigned)(st.st_mode & 07777), e->mode); bad++; }
                if ((st.st_uid != e->uid || st.st_gid != e->gid) && (geteuid() == 0 || !*pkg_root)) {
                    printf("%s: %s: owner %u:%u, expected %u:%u\n", p->name, e->path, (unsigned)st.st_uid, (unsigned)st.st_gid, e->uid, e->gid);
                    bad++;
                }
            }
            if (e->type == FT_LINK) {
                char t[PKG_PATH_MAX];
                ssize_t n = readlink(rpth, t, sizeof t - 1);
                if (n < 0 || (t[n] = 0, strcmp(t, e->target))) { printf("%s: %s: symlink target changed\n", p->name, e->path); bad++; }
            } else if (e->type == FT_FILE) {
                uint8_t h[32];
                uint64_t size;
                if (sha256_file(rpth, h, &size) < 0) {
                    if (errno == EACCES) { skipped++; pkg_note("%s: not readable by you, skipped", e->path); }
                    else { printf("%s: %s: %s\n", p->name, e->path, strerror(errno)); bad++; }
                } else if (size != e->size || memcmp(h, e->sha256, 32)) {
                    if (e->conffile) { printf("%s: %s: modified configuration file (that is allowed)\n", p->name, e->path); modconf++; }
                    else { printf("%s: %s: CONTENT CHANGED (SHA-256 mismatch)\n", p->name, e->path); bad++; }
                }
            }
            free(rpth);
        }
    }
    printf("pkg verify: %d entries checked, %d problem%s, %d modified configuration file%s%s\n", checked, bad,
           bad == 1 ? "" : "s", modconf, modconf == 1 ? "" : "s", skipped ? " (some files unreadable: run as root)" : "");
    db_free(&db);
    return bad ? 1 : 0;
}

/* ---- repositories ------------------------------------------------------------------------------- */

static int cmd_add_repo(int argc, char **argv) {
    int trusted = 0;
    const char *url = 0, *keyfile = 0;
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--trusted") || !strcmp(argv[i], "trusted=yes")) trusted = 1;
        else if (!url) url = argv[i];
        else if (!keyfile) keyfile = argv[i];
        else { pkg_err("usage: pkg add-repo URL [KEYFILE] [--trusted]"); return 2; }
    }
    if (!url) { pkg_err("usage: pkg add-repo URL [KEYFILE] [--trusted]"); return 2; }
    struct db db;
    begin_change(&db);
    db_free(&db);
    if (strncmp(url, "http://", 7) && strncmp(url, "file:", 5) && url[0] != '/') {
        pkg_err("%s: the URL must start with http://, file:// or /", url);
        return 1;
    }
    char *id = source_id(url);
    for (size_t i = 0; i < nsrc; i++) if (!strcmp(srcs[i].id, id)) { pkg_err("%s is already configured (%s line %d)", url, srcs[i].origin, srcs[i].line); return 1; }
    char *line;
    if (keyfile) {
        struct pubkey k;
        char err[200];
        if (key_read_public(keyfile, &k, err, sizeof err) < 0) { pkg_err("%s", err); return 1; }
        char *kd = rp(PKG_ETC "/keys");
        mkdir_p(kd, 0755);
        char *kp = xasprintf("%s/%s.pub", kd, id);
        char *text = key_public_line(k.key, k.comment);
        if (write_file_atomic(kp, text, strlen(text), 0644) < 0) { pkg_err("%s: %s", kp, strerror(errno)); return 1; }
        printf("Installed key %s (%s) as %s/keys/%s.pub\n", k.id, k.comment, PKG_ETC, id);
        free(text); free(kp); free(kd);
        line = xasprintf("repo %s [key=%s]\n", url, id);
    } else if (trusted) {
        line = xasprintf("repo %s [trusted=yes]\n", url);
        fprintf(stderr, "*** WARNING: %s will not be authenticated ([trusted=yes]).\n", url);
    } else line = xasprintf("repo %s\n", url);
    char *dd = rp(PKG_ETC "/sources.list.d");
    mkdir_p(dd, 0755);
    char *lp = xasprintf("%s/%s.list", dd, id);
    char *content = xasprintf("# added by pkg add-repo\n%s", line);
    int r = write_file_atomic(lp, content, strlen(content), 0644);
    if (r < 0) pkg_err("%s: %s", lp, strerror(errno));
    else printf("Added %s to %s/sources.list.d/%s.list; run 'pkg update' next.\n", url, PKG_ETC, id);
    free(content); free(lp); free(dd); free(line); free(id);
    return r < 0;
}

static int cmd_remove_repo(int argc, char **argv) {
    if (argc != 1) { pkg_err("usage: pkg remove-repo URL"); return 2; }
    struct db db;
    begin_change(&db);
    db_free(&db);
    char *id = source_id(argv[0]);
    struct source *s = 0;
    for (size_t i = 0; i < nsrc; i++) if (!strcmp(srcs[i].id, id) || !strcmp(srcs[i].url, argv[0])) s = &srcs[i];
    if (!s) { pkg_err("%s is not a configured source", argv[0]); free(id); return 1; }
    int r = 0;
    char *want = xasprintf("%s/sources.list.d/%s.list", PKG_ETC, s->id);
    if (!strcmp(s->origin, want)) {
        char *p = rp(want);
        if (unlink(p) < 0) { pkg_err("%s: %s", want, strerror(errno)); r = 1; }
        free(p);
    } else {
        /* comment the line out in the file it came from */
        char *p = rp(s->origin), *text;
        if (read_file(p, &text, 0) < 0) { pkg_err("%s: %s", s->origin, strerror(errno)); r = 1; }
        else {
            struct buf b = { 0 };
            int line = 0;
            char *t = text;
            for (char *l = strsep(&t, "\n"); l; l = strsep(&t, "\n")) {
                line++;
                if (!t && !*l) break;
                if (line == s->line) buf_printf(&b, "# removed by pkg remove-repo: %s\n", l);
                else buf_printf(&b, "%s\n", l);
            }
            if (write_file_atomic(p, b.p, b.n, 0644) < 0) { pkg_err("%s: %s", s->origin, strerror(errno)); r = 1; }
            buf_free(&b);
            free(text);
        }
        free(p);
    }
    char *ld = xasprintf("%s/%s", PKG_LISTS, s->id), *lp = rp(ld);
    rm_rf(lp);
    char *kl = xasprintf("%s/keys/%s.pub", PKG_ETC, s->id), *kp = rp(kl);
    if (unlink(kp) == 0) printf("Removed key %s\n", kl);
    if (!r) printf("Removed source %s\n", s->url);
    free(want); free(ld); free(lp); free(kl); free(kp); free(id);
    return r;
}

static int cmd_clean(void) {
    struct db db;
    begin_change(&db);
    db_free(&db);
    char *d = rp(PKG_CACHE);
    DIR *dir = opendir(d);
    int n = 0;
    uint64_t bytes = 0;
    if (dir) {
        struct dirent *de;
        while ((de = readdir(dir))) {
            if (!str_ends(de->d_name, ".k36pkg") && !str_ends(de->d_name, ".part")) continue;
            char *f = path_join(d, de->d_name);
            struct stat st;
            if (stat(f, &st) == 0) bytes += (uint64_t)st.st_size;
            if (unlink(f) == 0) n++;
            free(f);
        }
        closedir(dir);
    }
    free(d);
    char h[32];
    printf("Removed %d cached package%s (%s).\n", n, n == 1 ? "" : "s", human_size(bytes, h));
    return 0;
}

static int cmd_sources(void) {
    if (!nsrc) printf("(no sources configured)\n");
    for (size_t i = 0; i < nsrc; i++) {
        char *ip = list_path(&srcs[i], "INDEX");
        struct stat st;
        int have = stat(ip, &st) == 0;
        free(ip);
        printf("%s%s%s%s%s%s  [%s:%d]%s\n", srcs[i].url, srcs[i].trusted ? " [trusted=yes]" : "",
               srcs[i].key ? " key=" : "", srcs[i].key ? srcs[i].key : "",
               srcs[i].auth ? " auth=" : "", srcs[i].auth ? srcs[i].auth : "", srcs[i].origin, srcs[i].line,
               have ? "" : "  (not fetched yet)");
    }
    return 0;
}

static void usage(FILE *f) {
    fprintf(f,
        "usage: pkg [--root DIR] [-y] [-v] [--no-scripts] COMMAND [ARGS]\n"
        "Changing the system (as root, e.g. with sudo):\n"
        "  update                     fetch and verify the index of every source\n"
        "  upgrade                    upgrade every installed package to its newest version\n"
        "  install NAME[=VER]|FILE... install packages (and what they depend on)\n"
        "  reinstall NAME...          install the same version again\n"
        "  remove NAME...             remove packages (and what depends on them)\n"
        "  add-repo URL [KEY|--trusted]  add a source (KEY: its public key file)\n"
        "  remove-repo URL            remove a source\n"
        "  clean                      empty the download cache\n"
        "  recover                    finish or undo an interrupted transaction\n"
        "  configure                  run post-install scripts that have not run yet\n"
        "Queries (anyone):\n"
        "  list [--installed|--upgradable]   search WORD...   info NAME...\n"
        "  files NAME   owner PATH...   verify [NAME...]   sources\n"
        "Options: -y assume yes; -v verbose; --root DIR operate on the tree at DIR;\n"
        "  --no-scripts do not run maintainer scripts. See /usr/share/doc/pkg.txt.\n");
}

int main(int argc, char **argv) {
    pkg_progname = "pkg";
    setvbuf(stdout, 0, _IOLBF, 0);
    int i = 1;
    for (; i < argc && argv[i][0] == '-'; i++) {
        const char *o = argv[i];
        if (!strcmp(o, "-y") || !strcmp(o, "--yes")) opt_yes = 1;
        else if (!strcmp(o, "-v") || !strcmp(o, "--verbose")) pkg_verbose = 1;
        else if (!strcmp(o, "--no-scripts")) opt_noscripts = 1;
        else if (!strcmp(o, "--force-remove-essential")) opt_force_essential = 1;
        else if ((!strcmp(o, "--root") && i + 1 < argc) || str_starts(o, "--root=")) {
            char *r = xstrdup(o[6] == '=' ? o + 7 : argv[++i]);
            size_t l = strlen(r);
            while (l > 1 && r[l - 1] == '/') r[--l] = 0;
            if (!strcmp(r, "/")) r[0] = 0;
            else if (r[0] != '/') pkg_die("--root needs an absolute path");
            pkg_root = r;
            opt_root = *r != 0;
        } else if (!strcmp(o, "-h") || !strcmp(o, "--help")) { usage(stdout); return 0; }
        else if (!strcmp(o, "--version")) { printf("pkg %s\n", PKG_TOOL_VERSION); return 0; }
        else { pkg_err("unknown option %s", o); usage(stderr); return 2; }
    }
    if (i >= argc) { usage(stderr); return 2; }
    const char *cmd = argv[i++];
    /* options after the command (pkg upgrade -y) */
    int ac = 0;
    char **av = xcalloc((size_t)(argc - i + 1), sizeof *av);
    for (; i < argc; i++) {
        if (!strcmp(argv[i], "-y") || !strcmp(argv[i], "--yes")) opt_yes = 1;
        else if (!strcmp(argv[i], "-v") || !strcmp(argv[i], "--verbose")) pkg_verbose = 1;
        else if (!strcmp(argv[i], "--no-scripts")) opt_noscripts = 1;
        else if (!strcmp(argv[i], "--force-remove-essential")) opt_force_essential = 1;
        else av[ac++] = argv[i];
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, 0);
    sigaction(SIGTERM, &sa, 0);
    sigaction(SIGHUP, &sa, 0);
    umask(022);
    load_sources();

    if (!strcmp(cmd, "update")) return cmd_update();
    if (!strcmp(cmd, "upgrade")) { if (ac) { pkg_err("upgrade takes no package names (use install)"); return 2; } return cmd_change(0, av, 'u'); }
    if (!strcmp(cmd, "install")) { if (!ac) { pkg_err("usage: pkg install NAME..."); return 2; } return cmd_change(ac, av, 'i'); }
    if (!strcmp(cmd, "reinstall")) { if (!ac) { pkg_err("usage: pkg reinstall NAME..."); return 2; } opt_reinstall = 1; return cmd_change(ac, av, 'i'); }
    if (!strcmp(cmd, "remove")) { if (!ac) { pkg_err("usage: pkg remove NAME..."); return 2; } return cmd_change(ac, av, 'r'); }
    if (!strcmp(cmd, "list")) return cmd_list(ac, av);
    if (!strcmp(cmd, "search")) return cmd_search(ac, av);
    if (!strcmp(cmd, "info") || !strcmp(cmd, "show")) return cmd_info(ac, av);
    if (!strcmp(cmd, "files")) return cmd_files(ac, av);
    if (!strcmp(cmd, "owner")) return cmd_owner(ac, av);
    if (!strcmp(cmd, "verify")) return cmd_verify(ac, av);
    if (!strcmp(cmd, "add-repo")) return cmd_add_repo(ac, av);
    if (!strcmp(cmd, "remove-repo")) return cmd_remove_repo(ac, av);
    if (!strcmp(cmd, "clean")) return cmd_clean();
    if (!strcmp(cmd, "sources")) return cmd_sources();
    if (!strcmp(cmd, "recover") || !strcmp(cmd, "configure")) {
        struct db db;
        begin_change(&db);
        db_free(&db);
        return 0;
    }
    if (!strcmp(cmd, "help")) { usage(stdout); return 0; }
    pkg_err("unknown command '%s'", cmd);
    usage(stderr);
    return 2;
}
