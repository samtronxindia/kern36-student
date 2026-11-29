/* util.c - small helpers shared by pkg and the host tools: allocation that never returns
 * NULL, string lists and buffers, hex, files written atomically, path checks. */
#include "pkgcore.h"
#include <sha256.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <unistd.h>
#include <sys/stat.h>

const char *pkg_progname = "pkg";
int pkg_verbose;

static void vmsg(const char *kind, const char *fmt, va_list ap) {
    fflush(stdout);
    fprintf(stderr, "%s: %s", pkg_progname, kind);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
}
void pkg_err(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vmsg("", fmt, ap); va_end(ap); }
void pkg_warn(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vmsg("warning: ", fmt, ap); va_end(ap); }
void pkg_note(const char *fmt, ...) {
    if (!pkg_verbose) return;
    va_list ap; va_start(ap, fmt); vmsg("", fmt, ap); va_end(ap);
}
void pkg_die(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); vmsg("", fmt, ap); va_end(ap);
    exit(1);
}

void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) pkg_die("out of memory (%lu bytes)", (unsigned long)n);
    return p;
}
void *xcalloc(size_t n, size_t m) {
    void *p = calloc(n ? n : 1, m ? m : 1);
    if (!p) pkg_die("out of memory");
    return p;
}
void *xrealloc(void *p, size_t n) {
    p = realloc(p, n ? n : 1);
    if (!p) pkg_die("out of memory (%lu bytes)", (unsigned long)n);
    return p;
}
char *xstrdup(const char *s) { return xstrndup(s, strlen(s)); }
char *xstrndup(const char *s, size_t n) {
    size_t l = 0;
    while (l < n && s[l]) l++;
    char *p = xmalloc(l + 1);
    memcpy(p, s, l);
    p[l] = 0;
    return p;
}
char *xasprintf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *s = 0;
    int r = vasprintf(&s, fmt, ap);
    va_end(ap);
    if (r < 0 || !s) pkg_die("out of memory");
    return s;
}

/* ---- string lists -------------------------------------------------------------------- */
void sl_add_owned(struct strlist *l, char *s) {
    if (l->n == l->cap) { l->cap = l->cap ? l->cap * 2 : 8; l->v = xrealloc(l->v, l->cap * sizeof *l->v); }
    l->v[l->n++] = s;
}
void sl_add(struct strlist *l, const char *s) { sl_add_owned(l, xstrdup(s)); }
int sl_has(const struct strlist *l, const char *s) {
    for (size_t i = 0; i < l->n; i++) if (!strcmp(l->v[i], s)) return 1;
    return 0;
}
static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
void sl_sort(struct strlist *l) { if (l->n > 1) qsort(l->v, l->n, sizeof *l->v, cmp_str); }
void sl_free(struct strlist *l) {
    for (size_t i = 0; i < l->n; i++) free(l->v[i]);
    free(l->v);
    l->v = 0; l->n = l->cap = 0;
}

/* ---- buffers --------------------------------------------------------------------------- */
void buf_add(struct buf *b, const void *data, size_t n) {
    if (b->n + n + 1 > b->cap) {
        size_t c = b->cap ? b->cap : 256;
        while (c < b->n + n + 1) c *= 2;
        b->p = xrealloc(b->p, c);
        b->cap = c;
    }
    memcpy(b->p + b->n, data, n);
    b->n += n;
    b->p[b->n] = 0;
}
void buf_puts(struct buf *b, const char *s) { buf_add(b, s, strlen(s)); }
void buf_printf(struct buf *b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *s = 0;
    int r = vasprintf(&s, fmt, ap);
    va_end(ap);
    if (r < 0 || !s) pkg_die("out of memory");
    buf_add(b, s, (size_t)r);
    free(s);
}
char *buf_cstr(struct buf *b) { if (!b->p) buf_add(b, "", 0); return b->p; }
void buf_free(struct buf *b) { free(b->p); b->p = 0; b->n = b->cap = 0; }

/* ---- text ---------------------------------------------------------------------------------- */
void hex_encode(char *out, const uint8_t *in, size_t n) {
    static const char d[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) { out[2 * i] = d[in[i] >> 4]; out[2 * i + 1] = d[in[i] & 15]; }
    out[2 * n] = 0;
}
static int hexval(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
int hex_decode(uint8_t *out, size_t n, const char *in) {
    if (strlen(in) != 2 * n) return -1;
    for (size_t i = 0; i < n; i++) {
        int h = hexval(in[2 * i]), l = hexval(in[2 * i + 1]);
        if (h < 0 || l < 0) return -1;
        out[i] = (uint8_t)(h << 4 | l);
    }
    return 0;
}
char *str_trim(char *s) {
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\n' || s[n - 1] == '\r')) s[--n] = 0;
    return s;
}
int str_starts(const char *s, const char *p) { return strncmp(s, p, strlen(p)) == 0; }
int str_ends(const char *s, const char *x) {
    size_t a = strlen(s), b = strlen(x);
    return a >= b && !strcmp(s + a - b, x);
}
int parse_u64(const char *s, uint64_t *out) {
    if (!*s) return -1;
    uint64_t v = 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9') return -1;
        if (v > (UINT64_MAX - 9) / 10) return -1;
        v = v * 10 + (uint64_t)(*s - '0');
    }
    *out = v;
    return 0;
}
const char *human_size(uint64_t b, char buf[32]) {
    if (b < 1024) snprintf(buf, 32, "%lu B", (unsigned long)b);
    else if (b < 1024 * 1024) snprintf(buf, 32, "%lu.%lu KiB", (unsigned long)(b / 1024), (unsigned long)(b % 1024 * 10 / 1024));
    else snprintf(buf, 32, "%lu.%lu MiB", (unsigned long)(b >> 20), (unsigned long)((b & 0xfffff) * 10 >> 20));
    return buf;
}

char *esc_field(const char *s) {
    struct buf b = { 0 };
    if (!*s) buf_puts(&b, "\\0");
    for (; *s; s++) {
        switch (*s) {
        case '\\': buf_puts(&b, "\\\\"); break;
        case ' ': buf_puts(&b, "\\s"); break;
        case '\n': buf_puts(&b, "\\n"); break;
        case '\t': buf_puts(&b, "\\t"); break;
        default: buf_add(&b, s, 1);
        }
    }
    return buf_cstr(&b);
}
char *unesc_field(const char *s) {
    struct buf b = { 0 };
    if (!strcmp(s, "\\0")) return xstrdup("");
    for (; *s; s++) {
        if (*s == '\\' && s[1]) {
            s++;
            char c = *s == 's' ? ' ' : *s == 'n' ? '\n' : *s == 't' ? '\t' : *s;
            buf_add(&b, &c, 1);
        } else buf_add(&b, s, 1);
    }
    return buf_cstr(&b);
}

/* ---- files ----------------------------------------------------------------------------------- */
int write_all(int fd, const void *p, size_t n) {
    const char *c = p;
    while (n) {
        ssize_t w = write(fd, c, n);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        if (w == 0) { errno = EIO; return -1; }
        c += w; n -= (size_t)w;
    }
    return 0;
}
int read_full(int fd, void *p, size_t n) {
    char *c = p;
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, c + got, n - got);
        if (r < 0) { if (errno == EINTR) continue; return -1; }
        if (r == 0) break;
        got += (size_t)r;
    }
    return (int)got;
}
int read_file(const char *path, char **data, size_t *len) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    struct buf b = { 0 };
    char tmp[16384];
    for (;;) {
        ssize_t r = read(fd, tmp, sizeof tmp);
        if (r < 0) { if (errno == EINTR) continue; int e = errno; close(fd); buf_free(&b); errno = e; return -1; }
        if (r == 0) break;
        buf_add(&b, tmp, (size_t)r);
    }
    close(fd);
    buf_cstr(&b);
    *data = b.p;
    if (len) *len = b.n;
    return 0;
}
int fsync_dir_of(const char *path) {
    char *d = path_dirname(path);
    int fd = open(d, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    free(d);
    if (fd < 0) return -1;
    int r = fsync(fd);
    /* Some filesystems refuse fsync on a directory (EINVAL); the rename is still ordered
     * after the data by the file's own fsync. */
    if (r < 0 && errno == EINVAL) r = 0;
    close(fd);
    return r;
}
int write_file_atomic(const char *path, const void *data, size_t len, mode_t mode) {
    char *tmp = xasprintf("%s.tmp", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (fd < 0) { free(tmp); return -1; }
    if (write_all(fd, data, len) < 0 || fsync(fd) < 0) {
        int e = errno; close(fd); unlink(tmp); free(tmp); errno = e; return -1;
    }
    if (close(fd) < 0 || rename(tmp, path) < 0) { int e = errno; unlink(tmp); free(tmp); errno = e; return -1; }
    free(tmp);
    return fsync_dir_of(path);
}
int mkdir_p(const char *path, mode_t mode) {
    char *p = xstrdup(path);
    for (char *s = p + 1; ; s++) {
        if (*s == '/' || !*s) {
            char c = *s;
            *s = 0;
            if (mkdir(p, mode) < 0 && errno != EEXIST) { int e = errno; free(p); errno = e; return -1; }
            *s = c;
            if (!c) break;
        }
    }
    struct stat st;
    int r = stat(p, &st);
    free(p);
    if (r < 0) return -1;
    if (!S_ISDIR(st.st_mode)) { errno = ENOTDIR; return -1; }
    return 0;
}
int rm_rf(const char *path) {
    struct stat st;
    if (lstat(path, &st) < 0) return errno == ENOENT ? 0 : -1;
    if (!S_ISDIR(st.st_mode)) return unlink(path);
    DIR *d = opendir(path);
    if (!d) return -1;
    struct dirent *de;
    int r = 0;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char *c = path_join(path, de->d_name);
        if (rm_rf(c) < 0) r = -1;
        free(c);
    }
    closedir(d);
    if (rmdir(path) < 0) r = -1;
    return r;
}
int copy_file(const char *from, const char *to, mode_t mode) {
    int in = open(from, O_RDONLY | O_CLOEXEC);
    if (in < 0) return -1;
    int out = open(to, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (out < 0) { int e = errno; close(in); errno = e; return -1; }
    char *b = xmalloc(65536);
    int r = 0;
    for (;;) {
        ssize_t n = read(in, b, 65536);
        if (n < 0) { if (errno == EINTR) continue; r = -1; break; }
        if (n == 0) break;
        if (write_all(out, b, (size_t)n) < 0) { r = -1; break; }
    }
    free(b);
    int e = errno;
    if (r == 0 && fsync(out) < 0 && errno != EINVAL) { r = -1; e = errno; }
    close(in);
    if (close(out) < 0 && r == 0) { r = -1; e = errno; }
    errno = e;
    return r;
}
int sha256_file(const char *path, uint8_t out[32], uint64_t *size) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    struct sha256 c;
    sha256_init(&c);
    char *b = xmalloc(65536);
    uint64_t total = 0;
    for (;;) {
        ssize_t n = read(fd, b, 65536);
        if (n < 0) { if (errno == EINTR) continue; int e = errno; free(b); close(fd); errno = e; return -1; }
        if (n == 0) break;
        sha256_update(&c, b, (size_t)n);
        total += (uint64_t)n;
    }
    free(b);
    close(fd);
    sha256_final(&c, out);
    if (size) *size = total;
    return 0;
}

/* ---- paths ------------------------------------------------------------------------------------ */
int path_is_clean(const char *p) {
    size_t n = strlen(p);
    if (n < 2 || n >= PKG_PATH_MAX || p[0] != '/' || p[n - 1] == '/') return 0;
    const char *c = p;
    while (*c) {
        c++;                              /* skip '/' */
        const char *e = strchr(c, '/');
        size_t len = e ? (size_t)(e - c) : strlen(c);
        if (len == 0 || len > 255) return 0;
        if ((len == 1 && c[0] == '.') || (len == 2 && c[0] == '.' && c[1] == '.')) return 0;
        for (size_t i = 0; i < len; i++) if ((unsigned char)c[i] < 0x20 || c[i] == 0x7f) return 0;
        c += len;
    }
    return 1;
}
char *path_join(const char *a, const char *b) {
    size_t la = strlen(a);
    while (la && a[la - 1] == '/') la--;
    while (*b == '/') b++;
    return xasprintf("%.*s/%s", (int)la, a, b);
}
char *path_dirname(const char *p) {
    const char *s = strrchr(p, '/');
    if (!s) return xstrdup(".");
    if (s == p) return xstrdup("/");
    return xstrndup(p, (size_t)(s - p));
}
const char *path_basename(const char *p) {
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}
