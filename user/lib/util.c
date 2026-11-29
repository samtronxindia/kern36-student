/* util.c - helpers shared by the utilities (see util.h). */
#include "util.h"
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <pwd.h>
#include <grp.h>
#include <err.h>
#include <sys/ioctl.h>

void human_size(uint64_t bytes, char *buf, size_t cap) {
    static const char units[] = "BKMGTPE";
    int u = 0;
    uint64_t v = bytes, rem = 0;
    while (v >= 1024 && u < 6) { rem = v % 1024; v /= 1024; u++; }
    if (u == 0) { snprintf(buf, cap, "%lu", (unsigned long)v); return; }
    if (v < 10) {
        /* one decimal, rounded up like GNU: 1.1K for 1025 bytes */
        uint64_t tenth = (rem * 10 + 1023) / 1024;
        if (tenth >= 10) { v++; tenth = 0; }
        if (v < 10) { snprintf(buf, cap, "%lu.%lu%c", (unsigned long)v, (unsigned long)tenth, units[u]); return; }
    } else if (rem) {
        v++;
    }
    if (v >= 1024 && u < 6) { v = 1; u++; snprintf(buf, cap, "1.0%c", units[u]); return; }
    snprintf(buf, cap, "%lu%c", (unsigned long)v, units[u]);
}

void mode_string(mode_t m, char *s) {
    s[0] = S_ISDIR(m) ? 'd' : S_ISLNK(m) ? 'l' : S_ISCHR(m) ? 'c' : S_ISBLK(m) ? 'b' :
           S_ISFIFO(m) ? 'p' : S_ISSOCK(m) ? 's' : '-';
    const char *rwx = "rwxrwxrwx";
    for (int i = 0; i < 9; i++) s[i + 1] = (m & (0400 >> i)) ? rwx[i] : '-';
    if (m & S_ISUID) s[3] = (m & S_IXUSR) ? 's' : 'S';
    if (m & S_ISGID) s[6] = (m & S_IXGRP) ? 's' : 'S';
    if (m & S_ISVTX) s[9] = (m & S_IXOTH) ? 't' : 'T';
    s[10] = 0;
}

void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) errx(1, "out of memory");
    return p;
}
void *xrealloc(void *p, size_t n) {
    p = realloc(p, n ? n : 1);
    if (!p) errx(1, "out of memory");
    return p;
}
char *xstrdup(const char *s) {
    char *d = strdup(s);
    if (!d) errx(1, "out of memory");
    return d;
}

char *path_join(const char *dir, const char *name) {
    size_t dl = strlen(dir), nl = strlen(name);
    while (dl > 1 && dir[dl - 1] == '/') dl--;
    char *p = xmalloc(dl + nl + 2);
    memcpy(p, dir, dl);
    size_t k = dl;
    if (!(dl == 1 && dir[0] == '/')) p[k++] = '/';
    memcpy(p + k, name, nl + 1);
    return p;
}

long long parse_count(const char *s) {
    if (!*s) return -1;
    char *end;
    errno = 0;
    long long v = strtoll(s, &end, 10);
    if (*end || errno || v < 0) return -1;
    return v;
}

int write_all(int fd, const void *buf, size_t n) {
    const char *p = buf;
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

int term_width(int fd) {
    struct winsize ws;
    if (ioctl(fd, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) return ws.ws_col;
    const char *c = getenv("COLUMNS");
    if (c && atoi(c) > 0) return atoi(c);
    return 80;
}

int open_input(const char *path) {
    if (!strcmp(path, "-")) return 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) { warn("%s", path); return -1; }
    struct stat st;
    if (fstat(fd, &st) == 0 && S_ISDIR(st.st_mode)) {
        errno = EISDIR;
        warn("%s", path);
        close(fd);
        return -1;
    }
    return fd;
}

int copy_fd(int in, int out, int *which) {
    static char *buf;
    const size_t sz = 64 * 1024;
    if (!buf) buf = xmalloc(sz);
    for (;;) {
        ssize_t r = read(in, buf, sz);
        if (r < 0) { if (errno == EINTR) continue; if (which) *which = 0; return -1; }
        if (r == 0) return 0;
        if (write_all(out, buf, (size_t)r) < 0) { if (which) *which = 1; return -1; }
    }
}

const char *user_name(uid_t uid) {
    static char buf[16];
    static uid_t cached = (uid_t)-1;
    static char name[64];
    if (uid == cached) return name;
    struct passwd *pw = getpwuid(uid);
    if (!pw) { snprintf(buf, sizeof buf, "%u", uid); return buf; }
    strlcpy(name, pw->pw_name, sizeof name);
    cached = uid;
    return name;
}

const char *group_name(gid_t gid) {
    static char buf[16];
    static gid_t cached = (gid_t)-1;
    static char name[64];
    if (gid == cached) return name;
    struct group *gr = getgrgid(gid);
    if (!gr) { snprintf(buf, sizeof buf, "%u", gid); return buf; }
    strlcpy(name, gr->gr_name, sizeof name);
    cached = gid;
    return name;
}

int read_lines(FILE *f, struct lines *l) {
    char *line = 0;
    size_t cap = 0;
    ssize_t n;
    while ((n = getline(&line, &cap, f)) >= 0) {
        if (n > 0 && line[n - 1] == '\n') line[--n] = 0;
        if (l->n == l->cap) {
            l->cap = l->cap ? l->cap * 2 : 256;
            l->v = xrealloc(l->v, l->cap * sizeof *l->v);
            l->len = xrealloc(l->len, l->cap * sizeof *l->len);
        }
        l->v[l->n] = xmalloc((size_t)n + 1);
        memcpy(l->v[l->n], line, (size_t)n + 1);
        l->len[l->n] = (size_t)n;
        l->n++;
    }
    free(line);
    return ferror(f) ? -1 : (int)l->n;
}

void free_lines(struct lines *l) {
    for (size_t i = 0; i < l->n; i++) free(l->v[i]);
    free(l->v);
    free(l->len);
    memset(l, 0, sizeof *l);
}

#include <k36.h>
char *kinfo_text(int what) {
    size_t cap = 4096;
    for (int tries = 0; tries < 8; tries++) {
        char *buf = xmalloc(cap);
        long n = k36_kinfo(what, buf, cap);
        if (n < 0) { int e = errno; free(buf); errno = e; return 0; }
        if ((size_t)n < cap) return buf;
        free(buf);
        cap = (size_t)n + 1;
    }
    errno = ENOMEM;
    return 0;
}

int split_cols(char *line, char **cols, int max) {
    int n = 0;
    char *s = line;
    while (*s && n < max) {
        cols[n++] = s;
        if (n == max) break;
        char *sp = strchr(s, ' ');
        if (!sp) break;
        *sp = 0;
        s = sp + 1;
    }
    return n;
}
