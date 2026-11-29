/* pwd.c - the account databases: /etc/passwd, /etc/group, /etc/shadow (milestone 4).
 *
 * The files are plain text, one entry per line, fields separated by ':' (docs/security.md).
 * Every lookup reads the file from the start (they are small), so a change made by passwd
 * or useradd is seen at once. Results live in static buffers overwritten by the next call
 * of the same family. Lines that do not parse (wrong field count, a uid that is not a
 * number) are SKIPPED, never half-used: a damaged file cannot make an entry with uid 0
 * appear out of an empty field. */
#include <pwd.h>
#include <grp.h>
#include <shadow.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sha256.h>

#define LINE_MAX_ACCT 1024

/* Split s at ':' into exactly n fields (the last one takes the rest, minus the newline).
 * Returns the number of fields found. */
static int split(char *s, char **f, int n) {
    int k = 0;
    s[strcspn(s, "\n")] = 0;
    while (k < n) {
        f[k++] = s;
        char *c = strchr(s, ':');
        if (!c) break;
        if (k == n) break;               /* extra ':' in the last field: keep them */
        *c = 0;
        s = c + 1;
    }
    return k;
}

/* Strict decimal id: 0 .. 4294967294, digits only. */
static int parse_id(const char *s, unsigned *out) {
    if (!*s) return -1;
    unsigned long long v = 0;
    for (const char *p = s; *p; p++) {
        if (*p < '0' || *p > '9') return -1;
        v = v * 10 + (unsigned)(*p - '0');
        if (v > 4294967294ull) return -1;
    }
    *out = (unsigned)v;
    return 0;
}

/* Read one line; skips over-long lines entirely (they would otherwise be split in two). */
static char *get_line(FILE *f, char *buf, size_t cap) {
    while (fgets(buf, (int)cap, f)) {
        size_t n = strlen(buf);
        if (n == cap - 1 && buf[n - 1] != '\n') {      /* too long: discard the rest */
            int c;
            while ((c = getc(f)) != EOF && c != '\n') {}
            continue;
        }
        return buf;
    }
    return NULL;
}

/* ---- /etc/passwd ---- */

static char pwline[LINE_MAX_ACCT];
static struct passwd pwent;
static FILE *pwfile;

struct passwd *fgetpwent(FILE *f) {
    while (get_line(f, pwline, sizeof pwline)) {
        char *fl[7];
        unsigned u, g;
        if (pwline[0] == '#' || split(pwline, fl, 7) != 7) continue;
        if (!fl[0][0] || parse_id(fl[2], &u) < 0 || parse_id(fl[3], &g) < 0) continue;
        pwent.pw_name = fl[0]; pwent.pw_passwd = fl[1]; pwent.pw_uid = u; pwent.pw_gid = g;
        pwent.pw_gecos = fl[4]; pwent.pw_dir = fl[5]; pwent.pw_shell = fl[6];
        return &pwent;
    }
    return NULL;
}

void setpwent(void) { if (pwfile) rewind(pwfile); }
void endpwent(void) { if (pwfile) fclose(pwfile); pwfile = NULL; }
struct passwd *getpwent(void) {
    if (!pwfile && !(pwfile = fopen("/etc/passwd", "re"))) return NULL;
    return fgetpwent(pwfile);
}

static struct passwd *pw_search(const char *name, uid_t uid) {
    FILE *f = fopen("/etc/passwd", "re");
    if (!f) return NULL;
    struct passwd *p;
    while ((p = fgetpwent(f)) && (name ? strcmp(p->pw_name, name) : p->pw_uid != uid)) {}
    fclose(f);
    return p;
}
struct passwd *getpwuid(uid_t uid) { return pw_search(NULL, uid); }
struct passwd *getpwnam(const char *name) { return name ? pw_search(name, 0) : NULL; }

/* ---- /etc/group ---- */

static char grline[LINE_MAX_ACCT * 4];
static struct group grent;
static char *members[GR_MEM_MAX + 1];
static FILE *grfile;

struct group *fgetgrent(FILE *f) {
    while (get_line(f, grline, sizeof grline)) {
        char *fl[4];
        unsigned g;
        if (grline[0] == '#' || split(grline, fl, 4) != 4) continue;
        if (!fl[0][0] || parse_id(fl[2], &g) < 0) continue;
        grent.gr_name = fl[0]; grent.gr_passwd = fl[1]; grent.gr_gid = g;
        int m = 0;
        char *save, *tok;
        for (tok = strtok_r(fl[3], ",", &save); tok && m < GR_MEM_MAX; tok = strtok_r(NULL, ",", &save))
            members[m++] = tok;
        members[m] = NULL;
        grent.gr_mem = members;
        return &grent;
    }
    return NULL;
}

void setgrent(void) { if (grfile) rewind(grfile); }
void endgrent(void) { if (grfile) fclose(grfile); grfile = NULL; }
struct group *getgrent(void) {
    if (!grfile && !(grfile = fopen("/etc/group", "re"))) return NULL;
    return fgetgrent(grfile);
}

static struct group *gr_search(const char *name, gid_t gid) {
    FILE *f = fopen("/etc/group", "re");
    if (!f) return NULL;
    struct group *g;
    while ((g = fgetgrent(f)) && (name ? strcmp(g->gr_name, name) : g->gr_gid != gid)) {}
    fclose(f);
    return g;
}
struct group *getgrgid(gid_t gid) { return gr_search(NULL, gid); }
struct group *getgrnam(const char *name) { return name ? gr_search(name, 0) : NULL; }

int getgrouplist(const char *user, gid_t group, gid_t *groups, int *ngroups) {
    int n = 0, cap = *ngroups;
    if (n < cap) groups[n] = group;
    n++;
    FILE *f = fopen("/etc/group", "re");
    if (f) {
        struct group *g;
        while ((g = fgetgrent(f))) {
            if (g->gr_gid == group) continue;
            for (char **m = g->gr_mem; *m; m++) {
                if (strcmp(*m, user)) continue;
                int dup = 0;
                for (int i = 0; i < n && i < cap; i++) if (groups[i] == g->gr_gid) dup = 1;
                if (!dup) { if (n < cap) groups[n] = g->gr_gid; n++; }
                break;
            }
        }
        fclose(f);
    }
    *ngroups = n;
    return n > cap ? -1 : n;
}

int initgroups(const char *user, gid_t group) {
    gid_t list[NGROUPS_MAX];
    int n = NGROUPS_MAX;
    if (getgrouplist(user, group, list, &n) < 0) n = NGROUPS_MAX;   /* extra groups dropped */
    return setgroups((size_t)n, list);
}

/* ---- /etc/shadow ---- */

static char spline[LINE_MAX_ACCT];
static struct spwd spent;

static long num_or(const char *s, long dflt) {
    if (!*s) return dflt;
    char *e;
    long v = strtol(s, &e, 10);
    return *e ? dflt : v;
}

struct spwd *fgetspent(FILE *f) {
    while (get_line(f, spline, sizeof spline)) {
        char *fl[9];
        int n = spline[0] == '#' ? 0 : split(spline, fl, 9);
        if (n < 2 || !fl[0][0]) continue;
        for (int i = n; i < 9; i++) fl[i] = "";
        spent.sp_namp = fl[0]; spent.sp_pwdp = fl[1];
        spent.sp_lstchg = num_or(fl[2], -1); spent.sp_min = num_or(fl[3], -1);
        spent.sp_max = num_or(fl[4], -1); spent.sp_warn = num_or(fl[5], -1);
        spent.sp_inact = num_or(fl[6], -1); spent.sp_expire = num_or(fl[7], -1);
        spent.sp_flag = (unsigned long)num_or(fl[8], 0);
        return &spent;
    }
    return NULL;
}

struct spwd *getspnam(const char *name) {
    if (!name) { errno = EINVAL; return NULL; }
    FILE *f = fopen("/etc/shadow", "re");
    if (!f) return NULL;
    struct spwd *s;
    while ((s = fgetspent(f)) && strcmp(s->sp_namp, name)) {}
    if (!s) explicit_bzero(spline, sizeof spline);
    fclose(f);
    if (!s) errno = ENOENT;
    return s;
}
