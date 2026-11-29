/* sudo - run a command as another user (root by default), as allowed by /etc/sudo.conf.
 *
 *   sudo [-n] [-u USER] COMMAND [ARG...]     run COMMAND as USER (default root)
 *   sudo [-n] [-u USER] -i                   a login shell of USER (cd to USER's home)
 *   sudo [-n] [-u USER] -s [COMMAND...]      USER's shell (with -c "COMMAND..." if given)
 *   sudo -l                                  the rules that apply to you
 *   sudo -k                                  forget that you typed your password recently
 *   -n: never ask for a password (fail instead).
 *
 * kern36's own implementation (not the sudo.ws code), installed set-user-ID root. The policy
 * language is documented in /usr/share/doc/sudo.txt and docs/security.md, which also has the
 * threat model. Steps, in order (any failure stops everything: "refuse on any doubt"):
 *   1. sanity: we must be euid 0; descriptors 0-2 must be open (else /dev/null), umask 022;
 *   2. who is calling: the REAL uid (getuid) and the process's groups - never $USER etc.;
 *   3. read /etc/sudo.conf: must be a regular file owned by root, not writable by group or
 *      others, in a root-owned /etc that is not group/world-writable; any syntax error
 *      makes sudo refuse to run anything;
 *   4. find the command: an explicit path is made absolute (realpath); a bare name is
 *      searched in a FIXED safe PATH (/bin:/sbin:/usr/bin:/usr/sbin), never the caller's;
 *   5. the rules: the LAST matching rule decides; no match or "deny" -> refused and logged;
 *   6. authenticate the CALLER (not the target) with their own password: echo off, 3 tries,
 *      2 s delay after each failure, every failure logged to the kernel log (/dev/kmsg).
 *      Skipped for root, "nopass" rules, and with "persist" a ticket younger than 5 minutes
 *      for this user AND this login session (file /var/run/sudo/UID-SID, root-only
 *      directory, invalid after a reboot or once the session leader is gone);
 *   7. build the environment: by default a fresh one (TERM, PATH=/bin:/sbin:/usr/bin, HOME,
 *      USER, LOGNAME, SHELL of the target, SUDO_USER, SUDO_UID, SUDO_GID, SUDO_COMMAND);
 *      "keepenv" keeps the caller's minus dangerous variables (ENV, IFS, LD_* ...);
 *   8. close every descriptor above 2; drop to the target: setgroups, setgid, setuid (in
 *      this order) and verify all ids (real, effective, saved) before exec. */
#include <crypt.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <pwd.h>
#include <shadow.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sha256.h>
#include <k36.h>
#include "acct.h"

#define CONF "/etc/sudo.conf"
#define TSDIR "/var/run/sudo"
#define SAFE_PATH "/bin:/sbin:/usr/bin:/usr/sbin"
#define ENV_PATH "/bin:/sbin:/usr/bin"
#define PERSIST_SECONDS 300
#define TRIES 3
#define MAX_RULES 256
#define MAX_ARGS 32

/* ---- small helpers ----------------------------------------------------------------------- */

static void die(const char *fmt, ...) __attribute__((format(printf, 1, 2), noreturn));
static void die(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    fprintf(stderr, "sudo: %s\n", buf);
    exit(1);
}

static char *xdup(const char *s) {
    char *d = strdup(s);
    if (!d) die("out of memory");
    return d;
}

/* ---- the caller ------------------------------------------------------------------------- */

struct who {
    uid_t uid;
    gid_t gid;
    char name[64], home[256], shell[256];
    gid_t groups[NGROUPS_MAX + 1];
    int ngroups;
};

static void copy_pw(struct who *w, const struct passwd *pw) {
    if (strlen(pw->pw_name) >= sizeof w->name || strlen(pw->pw_dir) >= sizeof w->home ||
        strlen(pw->pw_shell) >= sizeof w->shell) die("bad /etc/passwd entry for uid %u", (unsigned)pw->pw_uid);
    w->uid = pw->pw_uid;
    w->gid = pw->pw_gid;
    strcpy(w->name, pw->pw_name);
    strcpy(w->home, pw->pw_dir);
    strcpy(w->shell, pw->pw_shell[0] ? pw->pw_shell : "/bin/sh");
}

static int in_groups(const struct who *w, gid_t g) {
    for (int i = 0; i < w->ngroups; i++) if (w->groups[i] == g) return 1;
    return 0;
}

/* ---- the policy file -------------------------------------------------------------------- */

struct rule {
    int permit, nopass, persist, keepenv;
    char *ident;            /* "user" or ":group" */
    char *target;           /* NULL = any */
    char *cmd;              /* NULL = any */
    int has_args, nargs;    /* "args" given: the arguments must be exactly args[] */
    char *args[MAX_ARGS];
    int line;
};
static struct rule rules[MAX_RULES];
static int nrules;

/* Verify that path is root-owned and not writable by group or others (and, for a file, a
 * regular file). Uses the open descriptor, so the checked object is the one we read. */
static void check_secure_fd(int fd, const char *path, int want_dir) {
    struct stat st;
    if (fstat(fd, &st) < 0) die("cannot stat %s: %s", path, strerror(errno));
    if (want_dir ? !S_ISDIR(st.st_mode) : !S_ISREG(st.st_mode)) die("%s is not a %s", path, want_dir ? "directory" : "regular file");
    if (st.st_uid != 0) die("%s is not owned by root; refusing to trust it", path);
    if (st.st_mode & 022) die("%s is writable by group or others (mode %o); refusing to trust it", path,
                              (unsigned)(st.st_mode & 07777));
}

static int is_option(const char *t) {
    return !strcmp(t, "nopass") || !strcmp(t, "persist") || !strcmp(t, "keepenv");
}

static void load_rules(void) {
    int dfd = open("/etc", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0) die("cannot open /etc: %s", strerror(errno));
    check_secure_fd(dfd, "/etc", 1);
    close(dfd);
    int fd = open(CONF, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) die("cannot open %s: %s", CONF, strerror(errno));
    check_secure_fd(fd, CONF, 0);
    FILE *f = fdopen(fd, "r");
    if (!f) die("cannot read %s", CONF);
    char line[1024];
    int ln = 0;
    while (fgets(line, sizeof line, f)) {
        ln++;
        if (!strchr(line, '\n') && !feof(f)) die("%s:%d: line too long", CONF, ln);
        char *hash = strchr(line, '#');
        if (hash) *hash = 0;
        char *tok[MAX_ARGS + 16];
        int nt = 0;
        char *save, *t;
        for (t = strtok_r(line, " \t\r\n", &save); t; t = strtok_r(NULL, " \t\r\n", &save)) {
            if (nt == (int)(sizeof tok / sizeof tok[0])) die("%s:%d: too many words", CONF, ln);
            tok[nt++] = t;
        }
        if (!nt) continue;
        if (nrules == MAX_RULES) die("%s: more than %d rules", CONF, MAX_RULES);
        struct rule *r = &rules[nrules];
        memset(r, 0, sizeof *r);
        r->line = ln;
        int i = 0;
        if (!strcmp(tok[i], "permit")) r->permit = 1;
        else if (strcmp(tok[i], "deny")) die("%s:%d: expected 'permit' or 'deny', found '%s'", CONF, ln, tok[i]);
        for (i++; i < nt && is_option(tok[i]); i++) {
            if (!r->permit) die("%s:%d: options are not allowed in a deny rule", CONF, ln);
            if (!strcmp(tok[i], "nopass")) r->nopass = 1;
            else if (!strcmp(tok[i], "persist")) r->persist = 1;
            else r->keepenv = 1;
        }
        if (i >= nt) die("%s:%d: missing user or :group", CONF, ln);
        const char *id = tok[i][0] == ':' ? tok[i] + 1 : tok[i];
        if (!acct_valid_name(id)) die("%s:%d: bad user or group name '%s'", CONF, ln, tok[i]);
        r->ident = xdup(tok[i++]);
        if (i < nt && !strcmp(tok[i], "as")) {
            if (++i >= nt || !acct_valid_name(tok[i])) die("%s:%d: 'as' needs a user name", CONF, ln);
            r->target = xdup(tok[i++]);
        }
        if (i < nt && !strcmp(tok[i], "cmd")) {
            if (++i >= nt || tok[i][0] != '/') die("%s:%d: 'cmd' needs an absolute path", CONF, ln);
            r->cmd = xdup(tok[i++]);
            if (i < nt && !strcmp(tok[i], "args")) {
                r->has_args = 1;
                for (i++; i < nt; i++) {
                    if (r->nargs == MAX_ARGS) die("%s:%d: too many arguments", CONF, ln);
                    r->args[r->nargs++] = xdup(tok[i]);
                }
            }
        }
        if (i < nt) die("%s:%d: unexpected '%s'", CONF, ln, tok[i]);
        nrules++;
    }
    if (ferror(f)) die("error reading %s", CONF);
    fclose(f);
}

static int ident_matches(const struct rule *r, const struct who *me) {
    if (r->ident[0] != ':') return !strcmp(r->ident, me->name);
    struct group *g = getgrnam(r->ident + 1);
    return g && in_groups(me, g->gr_gid);
}

static int cmd_matches(const struct rule *r, const char *cmd, int argc, char **argv) {
    if (!r->cmd) return 1;
    char canon[PATH_MAX];
    const char *rc = realpath(r->cmd, canon) ? canon : r->cmd;
    if (strcmp(rc, cmd) && strcmp(r->cmd, cmd)) return 0;
    if (!r->has_args) return 1;
    if (argc - 1 != r->nargs) return 0;
    for (int i = 0; i < r->nargs; i++) if (strcmp(r->args[i], argv[i + 1])) return 0;
    return 1;
}

/* The last rule matching (caller, target, command), or NULL. */
static const struct rule *decide(const struct who *me, const char *target, const char *cmd, int argc,
                                 char **argv) {
    const struct rule *m = NULL;
    for (int i = 0; i < nrules; i++) {
        const struct rule *r = &rules[i];
        if (!ident_matches(r, me)) continue;
        if (r->target && strcmp(r->target, target)) continue;
        if (!cmd_matches(r, cmd, argc, argv)) continue;
        m = r;
    }
    return m;
}

/* ---- tickets (persist) ------------------------------------------------------------------ */

struct ticket {
    uint32_t magic, uid;
    int32_t sid, pad;
    uint64_t leader_start_ms;   /* start time of the session leader (pid reuse) */
    int64_t boot_s;             /* realtime - monotonic: identifies this boot */
    int64_t auth_ns;            /* CLOCK_MONOTONIC at authentication */
};
#define TICKET_MAGIC 0x6b337473u

static int64_t mono_ns(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t) < 0) return -1;
    return (int64_t)t.tv_sec * 1000000000LL + t.tv_nsec;
}

static int64_t boot_id(void) {
    struct timespec r, m;
    if (clock_gettime(CLOCK_REALTIME, &r) < 0 || clock_gettime(CLOCK_MONOTONIC, &m) < 0) return 0;
    return (int64_t)r.tv_sec - (int64_t)m.tv_sec;
}

static uint64_t leader_start(pid_t sid) {
    struct k36_procinfo pi;
    for (int i = 0; k36_procinfo(i, &pi) == 0; i++) if (pi.pid == sid) return pi.start_ms + 1;
    return 0;                                   /* no such process: never matches */
}

/* Make sure a directory exists, belongs to root and is not writable by others. */
static int secure_dir(const char *path, mode_t mode) {
    if (mkdir(path, mode) < 0 && errno != EEXIST) return -1;
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return -1;
    struct stat st;
    int ok = fstat(fd, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == 0 && !(st.st_mode & 022);
    close(fd);
    return ok ? 0 : -1;
}

static int ticket_path(uid_t uid, char *out, size_t cap) {
    pid_t sid = getsid(0);
    if (sid <= 0) return -1;
    return snprintf(out, cap, "%s/%u-%d", TSDIR, (unsigned)uid, (int)sid) < (int)cap ? 0 : -1;
}

static int ticket_valid(uid_t uid) {
    char p[128];
    if (secure_dir("/var", 0755) < 0 || secure_dir("/var/run", 0755) < 0 || secure_dir(TSDIR, 0700) < 0) return 0;
    if (ticket_path(uid, p, sizeof p) < 0) return 0;
    int fd = open(p, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return 0;
    struct stat st;
    struct ticket t;
    int ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == 0 && !(st.st_mode & 077) &&
             read(fd, &t, sizeof t) == (ssize_t)sizeof t;
    close(fd);
    if (!ok) return 0;
    pid_t sid = getsid(0);
    int64_t now = mono_ns(), b = boot_id();
    if (t.magic != TICKET_MAGIC || t.uid != uid || t.sid != sid || t.leader_start_ms != leader_start(sid)) return 0;
    if (t.boot_s < b - 2 || t.boot_s > b + 2) return 0;            /* another boot, or the clock was set */
    if (now < t.auth_ns || now - t.auth_ns > (int64_t)PERSIST_SECONDS * 1000000000LL) return 0;
    return 1;
}

static void ticket_write(uid_t uid) {
    char p[128], tmp[160];
    if (secure_dir("/var", 0755) < 0 || secure_dir("/var/run", 0755) < 0 || secure_dir(TSDIR, 0700) < 0) return;
    if (ticket_path(uid, p, sizeof p) < 0) return;
    snprintf(tmp, sizeof tmp, "%s.new", p);
    unlink(tmp);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return;
    pid_t sid = getsid(0);
    struct ticket t = { TICKET_MAGIC, (uint32_t)uid, (int32_t)sid, 0, leader_start(sid), boot_id(), mono_ns() };
    int ok = write(fd, &t, sizeof t) == (ssize_t)sizeof t;
    if (close(fd) < 0) ok = 0;
    if (!ok || rename(tmp, p) < 0) unlink(tmp);
}

static void ticket_remove_all(uid_t uid) {
    DIR *d = opendir(TSDIR);
    if (!d) return;
    char prefix[24];
    snprintf(prefix, sizeof prefix, "%u-", (unsigned)uid);
    struct dirent *de;
    while ((de = readdir(d))) {
        if (strncmp(de->d_name, prefix, strlen(prefix))) continue;
        char p[300];
        snprintf(p, sizeof p, "%s/%s", TSDIR, de->d_name);
        unlink(p);
    }
    closedir(d);
}

/* ---- authentication --------------------------------------------------------------------- */

static void authenticate(const struct who *me, int noninteractive) {
    if (noninteractive) die("a password is required (and -n was given)");
    char hash[CRYPT_K36_MAX] = "", pass[256], prompt[128];
    struct spwd *sp = getspnam(me->name);
    if (sp && strlen(sp->sp_pwdp) < sizeof hash) strcpy(hash, sp->sp_pwdp);
    snprintf(prompt, sizeof prompt, "[sudo] password for %s: ", me->name);
    for (int t = 1; t <= TRIES; t++) {
        if (!getpass_tty(prompt, pass, sizeof pass)) { explicit_bzero(hash, sizeof hash); die("no password given"); }
        int ok = crypt_verify(pass, hash);
        explicit_bzero(pass, sizeof pass);
        if (ok) { explicit_bzero(hash, sizeof hash); return; }
        acct_log("sudo: %s (uid %u): incorrect password attempt %d of %d\n", me->name, (unsigned)me->uid, t, TRIES);
        struct timespec d = { 2, 0 };
        while (nanosleep(&d, &d) < 0 && errno == EINTR) {}
        if (t < TRIES) fprintf(stderr, "Sorry, try again.\n");
    }
    explicit_bzero(hash, sizeof hash);
    acct_log("sudo: %s (uid %u): %d incorrect password attempts, giving up\n", me->name, (unsigned)me->uid, TRIES);
    die("%d incorrect password attempts", TRIES);
}

/* ---- the command ------------------------------------------------------------------------ */

/* Absolute, canonical path of the program to run. A bare name is looked up in SAFE_PATH. */
static char *find_command(const char *name) {
    char buf[PATH_MAX];
    if (strchr(name, '/')) {
        if (!realpath(name, buf)) die("%s: %s", name, strerror(errno));
        return xdup(buf);
    }
    char path[] = SAFE_PATH;
    char *save, *dir;
    for (dir = strtok_r(path, ":", &save); dir; dir = strtok_r(NULL, ":", &save)) {
        if (snprintf(buf, sizeof buf, "%s/%s", dir, name) >= (int)sizeof buf) continue;
        struct stat st;
        if (stat(buf, &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0111)) {
            char canon[PATH_MAX];
            if (!realpath(buf, canon)) die("%s: %s", buf, strerror(errno));
            return xdup(canon);
        }
    }
    die("%s: command not found (searched %s)", name, SAFE_PATH);
}

/* ---- the environment -------------------------------------------------------------------- */

static char **envv;
static int envc, envcap;

static void env_add(const char *name, const char *value) {
    if (envc + 2 > envcap) {
        envcap = envcap ? envcap * 2 : 32;
        char **n = realloc(envv, sizeof(char *) * (size_t)envcap);
        if (!n) die("out of memory");
        envv = n;
    }
    size_t l = strlen(name) + strlen(value) + 2;
    char *s = malloc(l);
    if (!s) die("out of memory");
    snprintf(s, l, "%s=%s", name, value);
    for (int i = 0; i < envc; i++) {
        size_t nl = strlen(name);
        if (!strncmp(envv[i], name, nl) && envv[i][nl] == '=') { free(envv[i]); envv[i] = s; return; }
    }
    envv[envc++] = s;
    envv[envc] = NULL;
}

/* Variables that change how programs behave in ways that matter for security. */
static int dangerous(const char *e) {
    static const char *const bad[] = { "ENV=", "BASH_ENV=", "IFS=", "CDPATH=", "PS4=", "SHELLOPTS=",
                                       "MALLOC_CHECK=", "HOSTALIASES=", "TMPDIR=", NULL };
    if (!strncmp(e, "LD_", 3) || !strncmp(e, "SUDO_", 5)) return 1;
    for (int i = 0; bad[i]; i++) if (!strncmp(e, bad[i], strlen(bad[i]))) return 1;
    return !strchr(e, '=');
}

extern char **environ;

static void build_env(const struct rule *r, const struct who *me, const struct who *tg, const char *cmdline) {
    if (r && r->keepenv) {
        for (char **e = environ; *e; e++) {
            if (dangerous(*e)) continue;
            char *eq = strchr(*e, '=');
            char name[128];
            size_t nl = (size_t)(eq - *e);
            if (nl >= sizeof name) continue;
            memcpy(name, *e, nl);
            name[nl] = 0;
            env_add(name, eq + 1);
        }
    } else {
        const char *term = getenv("TERM");
        env_add("TERM", term && acct_valid_field(term) && strlen(term) < 64 ? term : "linux");
    }
    env_add("PATH", ENV_PATH);
    env_add("HOME", tg->home);
    env_add("USER", tg->name);
    env_add("LOGNAME", tg->name);
    env_add("SHELL", tg->shell);
    char num[16];
    env_add("SUDO_USER", me->name);
    snprintf(num, sizeof num, "%u", (unsigned)me->uid);
    env_add("SUDO_UID", num);
    snprintf(num, sizeof num, "%u", (unsigned)me->gid);
    env_add("SUDO_GID", num);
    env_add("SUDO_COMMAND", cmdline);
}

/* ---- main ------------------------------------------------------------------------------- */

static void usage(void) {
    fprintf(stderr, "usage: sudo [-n] [-u USER] COMMAND [ARG...]\n"
                    "       sudo [-n] [-u USER] -i | -s [COMMAND...]\n"
                    "       sudo -l | -k\n");
    exit(1);
}

int main(int argc, char **argv) {
    /* 1. sanity */
    for (int fd = 0; fd < 3; fd++) {
        if (fcntl(fd, F_GETFD) < 0) {      /* closed: fill with /dev/null so nothing lands on it */
            int n = open("/dev/null", O_RDWR);
            if (n != fd) _exit(1);
        }
    }
    umask(022);
    if (geteuid() != 0) die("must be owned by root and set-user-ID (chown root /bin/sudo; chmod 4755 /bin/sudo)");

    int opt_i = 0, opt_s = 0, opt_l = 0, opt_k = 0, opt_n = 0;
    const char *opt_u = NULL;
    int i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (!strcmp(argv[i], "--")) { i++; break; }
        const char *o = argv[i] + 1;
        while (*o) {
            switch (*o++) {
            case 'i': opt_i = 1; break;
            case 's': opt_s = 1; break;
            case 'l': opt_l = 1; break;
            case 'k': opt_k = 1; break;
            case 'n': opt_n = 1; break;
            case 'u':                                   /* -uUSER or -u USER */
                if (*o) { opt_u = o; o += strlen(o); }
                else if (i + 1 < argc) opt_u = argv[++i];
                else usage();
                break;
            default: usage();
            }
        }
    }
    if (opt_i + opt_s + opt_l + opt_k > 1) usage();

    /* 2. who is calling */
    struct who me, tg;
    memset(&me, 0, sizeof me);
    memset(&tg, 0, sizeof tg);
    struct passwd *pw = getpwuid(getuid());
    if (!pw) die("you (uid %u) do not exist in /etc/passwd", (unsigned)getuid());
    copy_pw(&me, pw);
    me.gid = getgid();
    me.groups[me.ngroups++] = getgid();
    gid_t sup[NGROUPS_MAX];
    int ns = getgroups(NGROUPS_MAX, sup);
    if (ns < 0) die("getgroups: %s", strerror(errno));
    for (int k = 0; k < ns; k++) if (!in_groups(&me, sup[k])) me.groups[me.ngroups++] = sup[k];

    if (opt_k) {
        if (argc != i) usage();
        ticket_remove_all(me.uid);
        return 0;
    }

    /* 3. the policy */
    load_rules();

    if (opt_l) {
        if (argc != i) usage();
        printf("User %s may run the following (the last matching rule wins):\n", me.name);
        int any = 0;
        for (int k = 0; k < nrules; k++) {
            const struct rule *r = &rules[k];
            if (!ident_matches(r, &me)) continue;
            any = 1;
            printf("    %s%s%s%s %s as %s cmd %s", r->permit ? "permit" : "deny", r->nopass ? " nopass" : "",
                   r->persist ? " persist" : "", r->keepenv ? " keepenv" : "", r->ident,
                   r->target ? r->target : "ANY", r->cmd ? r->cmd : "ANY");
            if (r->has_args) {
                printf(" args");
                for (int a = 0; a < r->nargs; a++) printf(" %s", r->args[a]);
            }
            printf("    (%s line %d)\n", CONF, r->line);
        }
        if (!any && me.uid != 0) printf("    nothing: %s has no rule for you\n", CONF);
        if (me.uid == 0) printf("    (root may run anything without a password)\n");
        return 0;
    }

    /* the target user */
    const char *tname = opt_u ? opt_u : "root";
    if (!acct_valid_name(tname)) die("invalid user name");
    struct passwd *tp = getpwnam(tname);
    if (!tp) die("unknown user %s", tname);
    copy_pw(&tg, tp);

    /* 4. the command and its argument vector */
    char **cargv;
    int cargc;
    char *path;
    char arg0[300];
    if (opt_i || opt_s) {
        path = find_command(tg.shell);
        const char *base = strrchr(tg.shell, '/');
        snprintf(arg0, sizeof arg0, "%s%s", opt_i ? "-" : "", base ? base + 1 : tg.shell);
        cargv = calloc(4, sizeof(char *));
        if (!cargv) die("out of memory");
        cargv[0] = arg0;
        cargc = 1;
        if (i < argc) {                     /* -s / -i with a command: shell -c "words" */
            size_t len = 1;
            for (int k = i; k < argc; k++) len += strlen(argv[k]) + 1;
            char *c = malloc(len);
            if (!c) die("out of memory");
            c[0] = 0;
            for (int k = i; k < argc; k++) { if (k > i) strcat(c, " "); strcat(c, argv[k]); }
            cargv[1] = "-c";
            cargv[2] = c;
            cargc = 3;
        }
    } else {
        if (i >= argc) usage();
        path = find_command(argv[i]);
        cargv = &argv[i];
        cargc = argc - i;
    }
    char cmdline[1024];
    snprintf(cmdline, sizeof cmdline, "%s", path);
    for (int k = 1; k < cargc; k++) {
        size_t l = strlen(cmdline);
        snprintf(cmdline + l, sizeof cmdline - l, " %s", cargv[k]);
    }

    /* 5. the rules (root may do anything) */
    const struct rule *r = NULL;
    if (me.uid != 0) {
        r = decide(&me, tg.name, path, cargc, cargv);
        if (!r || !r->permit) {
            acct_log("sudo: %s (uid %u): command NOT allowed: %s as %s\n", me.name, (unsigned)me.uid, cmdline, tg.name);
            die("%s is not allowed to run '%s' as %s on this system (see sudo -l)", me.name, cmdline, tg.name);
        }
    }

    /* 6. authenticate the caller */
    if (me.uid != 0 && !r->nopass) {
        if (!(r->persist && ticket_valid(me.uid))) {
            authenticate(&me, opt_n);
            if (r->persist) ticket_write(me.uid);
        }
    }

    /* 7. environment */
    build_env(r, &me, &tg, cmdline);
    char cwd[PATH_MAX];
    if (!getcwd(cwd, sizeof cwd)) snprintf(cwd, sizeof cwd, "(unknown)");
    acct_log("sudo: %s : PWD=%s ; USER=%s ; COMMAND=%s\n", me.name, cwd, tg.name, cmdline);

    /* 8. descriptors, then become the target and make sure it worked */
    for (int fd = 3; fd < 1024; fd++) close(fd);
    struct passwd tpw = { tg.name, "x", tg.uid, tg.gid, "", tg.home, tg.shell };
    if (acct_become(&tpw) < 0) die("cannot become %s: %s", tg.name, strerror(errno));
    if (opt_i && chdir(tg.home) < 0) {
        fprintf(stderr, "sudo: cannot change to %s: %s\n", tg.home, strerror(errno));
        if (chdir("/") < 0) die("cannot change to /");
    }
    signal(SIGINT, SIG_DFL);
    signal(SIGQUIT, SIG_DFL);
    execve(path, cargv, envv);
    die("%s: %s", path, strerror(errno));
}
