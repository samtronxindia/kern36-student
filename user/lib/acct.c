/* acct.c - safe updates of the account files and other helpers of the account tools.
 * See acct.h. Security-sensitive: every return value is checked; on any doubt we fail. */
#include "acct.h"
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sha256.h>

static int lock_held;

static void nap_ms(long ms) {
    struct timespec t = { ms / 1000, (ms % 1000) * 1000000L };
    while (nanosleep(&t, &t) < 0 && errno == EINTR) {}
}

int acct_lock(const char *prog) {
    for (int tries = 0; tries < 100; tries++) {
        int fd = open(ACCT_LOCK, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd >= 0) {
            char pid[24];
            int n = snprintf(pid, sizeof pid, "%d\n", (int)getpid());
            if (write(fd, pid, (size_t)n) != n || close(fd) < 0) {
                unlink(ACCT_LOCK);
                fprintf(stderr, "%s: cannot write %s\n", prog, ACCT_LOCK);
                return -1;
            }
            lock_held = 1;
            return 0;
        }
        if (errno != EEXIST) {
            fprintf(stderr, "%s: cannot lock the account files (%s): %s\n", prog, ACCT_LOCK, strerror(errno));
            return -1;
        }
        /* Stale lock? Its owner must still exist. */
        char buf[24] = "";
        int lf = open(ACCT_LOCK, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (lf >= 0) {
            ssize_t n = read(lf, buf, sizeof buf - 1);
            close(lf);
            buf[n > 0 ? n : 0] = 0;
            long owner = strtol(buf, NULL, 10);
            if (owner > 0 && kill((pid_t)owner, 0) < 0 && errno == ESRCH) {
                unlink(ACCT_LOCK);
                continue;
            }
        }
        nap_ms(100);
    }
    fprintf(stderr, "%s: the account files are locked (%s); try again later\n", prog, ACCT_LOCK);
    return -1;
}

void acct_unlock(void) {
    if (lock_held) unlink(ACCT_LOCK);
    lock_held = 0;
}

char *acct_read(const char *path, size_t *len) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    size_t cap = 4096, n = 0;
    char *b = malloc(cap + 1);
    while (b) {
        if (n == cap) {
            if (cap >= (1u << 20)) { free(b); b = NULL; errno = EFBIG; break; }
            char *nb = realloc(b, cap * 2 + 1);
            if (!nb) { free(b); b = NULL; break; }
            b = nb;
            cap *= 2;
        }
        ssize_t r = read(fd, b + n, cap - n);
        if (r < 0) { if (errno == EINTR) continue; free(b); b = NULL; break; }
        if (r == 0) break;
        n += (size_t)r;
    }
    close(fd);
    if (!b) return NULL;
    b[n] = 0;
    if (memchr(b, 0, n)) { free(b); errno = EINVAL; return NULL; }   /* not a text file */
    if (len) *len = n;
    return b;
}

int acct_replace(const char *path, const char *data, size_t len, mode_t mode, uid_t uid, gid_t gid) {
    char tmp[256];
    if (snprintf(tmp, sizeof tmp, "%s.new", path) >= (int)sizeof tmp) { errno = ENAMETOOLONG; return -1; }
    unlink(tmp);                               /* a leftover of a crashed update (we hold the lock) */
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return -1;
    size_t done = 0;
    while (done < len) {
        ssize_t w = write(fd, data + done, len - done);
        if (w < 0) { if (errno == EINTR) continue; goto fail; }
        done += (size_t)w;
    }
    /* Owner first, then mode: the file is never more open than the final mode allows. */
    if (fchown(fd, uid, gid) < 0 || fchmod(fd, mode) < 0 || fsync(fd) < 0) goto fail;
    if (close(fd) < 0) { fd = -1; goto fail; }
    fd = -1;
    if (rename(tmp, path) < 0) goto fail;
    sync();
    return 0;
fail:;
    int e = errno;
    if (fd >= 0) close(fd);
    unlink(tmp);
    errno = e;
    return -1;
}

void sb_add(struct sbuf *b, const char *s, size_t n) {
    if (b->oom) return;
    if (b->n + n + 1 > b->cap) {
        size_t nc = b->cap ? b->cap : 256;
        while (nc < b->n + n + 1) nc *= 2;
        char *ns = realloc(b->s, nc);
        if (!ns) { b->oom = 1; return; }
        b->s = ns;
        b->cap = nc;
    }
    memcpy(b->s + b->n, s, n);
    b->n += n;
    b->s[b->n] = 0;
}
void sb_str(struct sbuf *b, const char *s) { sb_add(b, s, strlen(s)); }
void sb_fmt(struct sbuf *b, const char *fmt, ...) {
    char tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < 0 || n >= (int)sizeof tmp) { b->oom = 1; return; }
    sb_add(b, tmp, (size_t)n);
}

int acct_valid_name(const char *s) {
    if (!s || !*s || strlen(s) > 32) return 0;
    if (!((*s >= 'a' && *s <= 'z') || *s == '_')) return 0;
    for (const char *p = s; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '_' || *p == '-')) return 0;
    return 1;
}

int acct_valid_field(const char *s) {
    for (; *s; s++) if (*s == ':' || (unsigned char)*s < 32 || *s == 127) return 0;
    return 1;
}

static int parse_num(const char *s, unsigned *out) {
    if (!*s) return -1;
    unsigned long long v = 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9') return -1;
        v = v * 10 + (unsigned)(*s - '0');
        if (v > 4294967294ull) return -1;
    }
    *out = (unsigned)v;
    return 0;
}

int acct_user_id(const char *s, uid_t *out) {
    struct passwd *pw = getpwnam(s);
    if (pw) { *out = pw->pw_uid; return 0; }
    unsigned v;
    if (parse_num(s, &v) < 0) return -1;
    *out = v;
    return 0;
}

int acct_group_id(const char *s, gid_t *out) {
    struct group *gr = getgrnam(s);
    if (gr) { *out = gr->gr_gid; return 0; }
    unsigned v;
    if (parse_num(s, &v) < 0) return -1;
    *out = v;
    return 0;
}

int acct_line_is(const char *line, size_t len, const char *name) {
    size_t n = strlen(name);
    return len > n && !strncmp(line, name, n) && line[n] == ':';
}

void acct_log(const char *fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n >= (int)sizeof buf) n = sizeof buf - 1;
    int fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC | O_NOCTTY);
    if (fd < 0) return;
    if (write(fd, buf, (size_t)n) < 0) {}
    close(fd);
}

void acct_block_signals(int on) {
    static sigset_t old;
    if (on) {
        sigset_t s;
        sigemptyset(&s);
        sigaddset(&s, SIGINT); sigaddset(&s, SIGQUIT); sigaddset(&s, SIGTERM);
        sigaddset(&s, SIGHUP); sigaddset(&s, SIGTSTP);
        sigprocmask(SIG_BLOCK, &s, &old);
    } else {
        sigprocmask(SIG_SETMASK, &old, NULL);
    }
}

int acct_check_ids(uid_t uid, gid_t gid) {
    uid_t r, e, s;
    gid_t rg, eg, sg;
    if (getresuid(&r, &e, &s) < 0 || getresgid(&rg, &eg, &sg) < 0) return -1;
    if (r != uid || e != uid || s != uid || rg != gid || eg != gid || sg != gid) return -1;
    /* Dropping root must be permanent: getting it back must fail. */
    if (uid != 0 && (setuid(0) == 0 || seteuid(0) == 0)) return -1;
    return 0;
}

int acct_become(const struct passwd *pw) {
    if (initgroups(pw->pw_name, pw->pw_gid) < 0) return -1;
    if (setgid(pw->pw_gid) < 0) return -1;
    if (setuid(pw->pw_uid) < 0) return -1;
    return acct_check_ids(pw->pw_uid, pw->pw_gid);
}

/* Is name an element of the comma-separated list? */
static int in_list(const char *list, const char *name, size_t nlen) {
    const char *p = list;
    while (p && *p) {
        size_t l = strcspn(p, ",");
        if (l == nlen && !strncmp(p, name, nlen)) return 1;
        p += l;
        if (*p == ',') p++;
    }
    return 0;
}

int acct_group_members(const char *user, const char *list, int how) {
    size_t len, ulen = strlen(user);
    char *old = acct_read(ACCT_GROUP, &len);
    if (!old) return -1;
    struct sbuf b = { 0 };
    for (char *line = old; *line;) {
        char *nl = strchr(line, '\n');
        size_t n = nl ? (size_t)(nl - line) : strlen(line);
        /* name:passwd:gid:members - find the third ':' */
        const char *c1 = memchr(line, ':', n), *c2 = c1 ? memchr(c1 + 1, ':', n - (size_t)(c1 + 1 - line)) : NULL;
        const char *c3 = c2 ? memchr(c2 + 1, ':', n - (size_t)(c2 + 1 - line)) : NULL;
        if (!c3 || line[0] == '#') {                  /* not a group line: keep as it is */
            sb_add(&b, line, n);
            sb_str(&b, "\n");
        } else {
            size_t gl = (size_t)(c1 - line);
            char gname[64];
            int listed = 0;
            if (gl < sizeof gname) { memcpy(gname, line, gl); gname[gl] = 0; listed = list && in_list(list, gname, gl); }
            const char *mem = c3 + 1;
            size_t ml = n - (size_t)(mem - line);
            char *members = malloc(ml + 1);
            if (!members) { free(old); free(b.s); errno = ENOMEM; return -1; }
            memcpy(members, mem, ml);
            members[ml] = 0;
            int was = in_list(members, user, ulen);
            int want = how == ACCT_MEM_DEL ? 0 : how == ACCT_MEM_SET ? listed : (was || listed);
            sb_add(&b, line, (size_t)(mem - line));
            int first = 1;
            char *save, *tok;
            for (tok = strtok_r(members, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
                if (!strcmp(tok, user)) continue;          /* re-added below if wanted */
                if (!first) sb_str(&b, ",");
                sb_str(&b, tok);
                first = 0;
            }
            if (want) { if (!first) sb_str(&b, ","); sb_str(&b, user); }
            sb_str(&b, "\n");
            free(members);
        }
        line += n + (nl ? 1 : 0);
    }
    free(old);
    if (b.oom) { free(b.s); errno = ENOMEM; return -1; }
    int r = acct_replace(ACCT_GROUP, b.s, b.n, 0644, 0, 0);
    free(b.s);
    return r;
}

int acct_remove_line(const char *path, const char *name, mode_t mode) {
    size_t len;
    char *old = acct_read(path, &len);
    if (!old) return -1;
    struct sbuf b = { 0 };
    int removed = 0;
    for (char *line = old; *line;) {
        char *nl = strchr(line, '\n');
        size_t n = nl ? (size_t)(nl - line) : strlen(line);
        if (acct_line_is(line, n, name)) removed = 1;
        else { sb_add(&b, line, n); sb_str(&b, "\n"); }
        line += n + (nl ? 1 : 0);
    }
    explicit_bzero(old, len);
    free(old);
    int r = 0;
    if (b.oom) { errno = ENOMEM; r = -1; }
    else if (removed) r = acct_replace(path, b.s ? b.s : "", b.n, mode, 0, 0);
    if (b.s) { explicit_bzero(b.s, b.cap); free(b.s); }
    return r < 0 ? -1 : removed;
}
