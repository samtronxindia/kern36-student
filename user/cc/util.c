/* util.c - memory, strings, hash tables, files and diagnostics for the toolchain. */
#include "cc.h"
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <setjmp.h>

const char *progname = "cc";

void fatal(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "%s: ", progname);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    exit(1);
}

void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) fatal("out of memory (allocating %lu bytes)", (unsigned long)n);
    return p;
}
void *xcalloc(size_t n, size_t m) {
    void *p = calloc(n ? n : 1, m ? m : 1);
    if (!p) fatal("out of memory (allocating %lu bytes)", (unsigned long)(n * m));
    return p;
}
void *xrealloc(void *p, size_t n) {
    p = realloc(p, n ? n : 1);
    if (!p) fatal("out of memory (allocating %lu bytes)", (unsigned long)n);
    return p;
}
char *xstrdup(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = xmalloc(n);
    memcpy(p, s, n);
    return p;
}

/* ---- the arena: a list of big chunks, freed all at once ---------------------------- */
typedef struct Chunk Chunk;
struct Chunk {
    Chunk *next;
    size_t size, used;
    /* data follows, 16-byte aligned */
};
#define CHUNK_HDR 32
#define CHUNK_SIZE (256 * 1024)
static Chunk *chunks;
static size_t arena_total;

void *aalloc(size_t n) {
    n = (n + 15) & ~(size_t)15;
    if (!chunks || chunks->used + n > chunks->size) {
        size_t sz = n > CHUNK_SIZE / 4 ? n : CHUNK_SIZE;
        Chunk *c = xmalloc(CHUNK_HDR + sz);
        c->size = sz;
        c->used = 0;
        if (chunks && sz != CHUNK_SIZE) {
            /* a big one-off block: keep filling the current chunk afterwards */
            c->used = sz;
            c->next = chunks->next;
            chunks->next = c;
            arena_total += sz;
            memset((char *)c + CHUNK_HDR, 0, n);
            return (char *)c + CHUNK_HDR;
        }
        c->next = chunks;
        chunks = c;
        arena_total += sz;
    }
    void *p = (char *)chunks + CHUNK_HDR + chunks->used;
    chunks->used += n;
    memset(p, 0, n);
    return p;
}

void arena_release(void) {
    while (chunks) {
        Chunk *n = chunks->next;
        free(chunks);
        chunks = n;
    }
    arena_total = 0;
}
size_t arena_bytes(void) { return arena_total; }

char *astrndup(const char *s, size_t n) {
    char *p = aalloc(n + 1);
    memcpy(p, s, n);
    p[n] = 0;
    return p;
}
char *astrdup(const char *s) { return astrndup(s, strlen(s)); }

char *aformat(const char *fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n < (int)sizeof buf) return astrndup(buf, n);
    char *p = aalloc(n + 1);
    va_start(ap, fmt);
    vsnprintf(p, n + 1, fmt, ap);
    va_end(ap);
    return p;
}

uint64_t align_to(uint64_t n, uint64_t a) {
    if (a <= 1) return n;
    return (n + a - 1) / a * a;
}

/* ---- growable strings ------------------------------------------------------------- */
static void sb_grow(StrBuf *b, size_t extra) {
    if (b->len + extra + 1 <= b->cap) return;
    size_t c = b->cap ? b->cap * 2 : 256;
    while (c < b->len + extra + 1) c *= 2;
    b->p = xrealloc(b->p, c);
    b->cap = c;
}
void sb_putc(StrBuf *b, int c) {
    sb_grow(b, 1);
    b->p[b->len++] = (char)c;
    b->p[b->len] = 0;
}
void sb_add(StrBuf *b, const void *p, size_t n) {
    sb_grow(b, n);
    memcpy(b->p + b->len, p, n);
    b->len += n;
    b->p[b->len] = 0;
}
void sb_puts(StrBuf *b, const char *s) { sb_add(b, s, strlen(s)); }
void sb_printf(StrBuf *b, const char *fmt, ...) {
    va_list ap;
    sb_grow(b, 128);
    va_start(ap, fmt);
    int n = vsnprintf(b->p + b->len, b->cap - b->len, fmt, ap);
    va_end(ap);
    if ((size_t)n >= b->cap - b->len) {
        sb_grow(b, n);
        va_start(ap, fmt);
        vsnprintf(b->p + b->len, b->cap - b->len, fmt, ap);
        va_end(ap);
    }
    b->len += n;
}
void sb_free(StrBuf *b) {
    free(b->p);
    b->p = NULL;
    b->len = b->cap = 0;
}

void vec_push(Vec *v, void *p) {
    if (v->len == v->cap) {
        v->cap = v->cap ? v->cap * 2 : 16;
        v->data = xrealloc(v->data, sizeof(void *) * v->cap);
    }
    v->data[v->len++] = p;
}
void vec_free(Vec *v) {
    free(v->data);
    v->data = NULL;
    v->len = v->cap = 0;
}

/* ---- hash map: open addressing, FNV-1a ----------------------------------------------- */
struct HashEnt {
    const char *key;
    int len;
    void *val;
};
#define TOMBSTONE ((const char *)-1)

static uint32_t fnv(const char *s, int len) {
    uint32_t h = 2166136261u;
    for (int i = 0; i < len; i++) h = (h ^ (unsigned char)s[i]) * 16777619u;
    return h;
}

static void hm_rehash(HashMap *m) {
    int ncap = m->cap ? m->cap : 64;
    while (m->live * 2 >= ncap) ncap *= 2;
    if (m->cap && m->live * 4 < m->cap && m->cap > 64) ncap = m->cap;
    struct HashEnt *old = m->ents;
    int ocap = m->cap;
    m->ents = xcalloc(ncap, sizeof *m->ents);
    m->cap = ncap;
    m->used = m->live = 0;
    for (int i = 0; i < ocap; i++) {
        if (!old[i].key || old[i].key == TOMBSTONE) continue;
        uint32_t h = fnv(old[i].key, old[i].len);
        for (int j = 0;; j++) {
            struct HashEnt *e = &m->ents[(h + j) & (ncap - 1)];
            if (!e->key) {
                *e = old[i];
                m->used++;
                m->live++;
                break;
            }
        }
    }
    free(old);
}

static struct HashEnt *hm_find(HashMap *m, const char *key, int len) {
    if (!m->cap) return NULL;
    uint32_t h = fnv(key, len);
    for (int j = 0; j < m->cap; j++) {
        struct HashEnt *e = &m->ents[(h + j) & (m->cap - 1)];
        if (!e->key) return NULL;
        if (e->key != TOMBSTONE && e->len == len && !memcmp(e->key, key, len)) return e;
    }
    return NULL;
}

void *hm_get(HashMap *m, const char *key, int len) {
    struct HashEnt *e = hm_find(m, key, len);
    return e ? e->val : NULL;
}

void hm_put(HashMap *m, const char *key, int len, void *val) {
    struct HashEnt *e = hm_find(m, key, len);
    if (e) {
        e->val = val;
        return;
    }
    if (!m->cap || (m->used + 1) * 4 >= m->cap * 3) hm_rehash(m);
    uint32_t h = fnv(key, len);
    for (int j = 0;; j++) {
        e = &m->ents[(h + j) & (m->cap - 1)];
        if (!e->key || e->key == TOMBSTONE) {
            if (!e->key) m->used++;
            e->key = key;
            e->len = len;
            e->val = val;
            m->live++;
            return;
        }
    }
}

void hm_del(HashMap *m, const char *key, int len) {
    struct HashEnt *e = hm_find(m, key, len);
    if (e) {
        e->key = TOMBSTONE;
        e->val = NULL;
        m->live--;
    }
}

void hm_free(HashMap *m) {
    free(m->ents);
    m->ents = NULL;
    m->cap = m->used = m->live = 0;
}

/* ---- files ----------------------------------------------------------------------- */
char *read_file(const char *path, size_t *lenp) {
    int fd = strcmp(path, "-") ? open(path, O_RDONLY) : 0;
    if (fd < 0) return NULL;
    size_t cap = 8192, len = 0;
    char *buf = xmalloc(cap);
    for (;;) {
        if (len + 4096 + 2 > cap) {
            cap *= 2;
            buf = xrealloc(buf, cap);
        }
        ssize_t n = read(fd, buf + len, cap - len - 2);
        if (n < 0) {
            if (fd) close(fd);
            free(buf);
            return NULL;
        }
        if (n == 0) break;
        len += n;
    }
    if (fd) close(fd);
    buf[len] = 0;
    buf[len + 1] = 0;
    if (lenp) *lenp = len;
    return buf;
}

int write_file(const char *path, const void *p, size_t n) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return -1;
    const char *c = p;
    while (n > 0) {
        ssize_t w = write(fd, c, n);
        if (w <= 0) {
            close(fd);
            return -1;
        }
        c += w;
        n -= w;
    }
    return close(fd);
}

/* ---- diagnostics ------------------------------------------------------------------- */
int nerrors, nwarnings, opt_w, opt_werror, opt_wall, opt_wextra;
int max_errors = 20;

static int use_color(void) {
    static int c = -1;
    if (c < 0) {
        const char *t = getenv("TERM");
        c = isatty(2) && t && strcmp(t, "dumb") && !getenv("NO_COLOR");
    }
    return c;
}

/* "file:line:col: kind: message", then the source line and a caret under the column. */
static void vdiag(SrcFile *f, int line, const char *loc, const char *kind, const char *color,
                  const char *fmt, va_list ap) {
    const char *name = f ? f->display : progname;
    int col = 1;
    const char *ls = loc, *le = loc;
    if (f && loc) {
        while (ls > f->contents && ls[-1] != '\n') ls--;
        for (const char *p = ls; p < loc; p++) col += (*p == '\t') ? 8 - (col - 1) % 8 : 1;
        while (*le && *le != '\n') le++;
    }
    if (f) {
        if (use_color()) fprintf(stderr, "\033[1m");
        fprintf(stderr, "%s:%d:%d: ", name, line + f->line_delta, col);
    } else {
        fprintf(stderr, "%s: ", name);
    }
    if (use_color()) fprintf(stderr, "%s%s:\033[0m\033[1m ", color, kind);
    else fprintf(stderr, "%s: ", kind);
    vfprintf(stderr, fmt, ap);
    if (use_color()) fprintf(stderr, "\033[0m");
    fputc('\n', stderr);
    if (f && loc) {
        fprintf(stderr, "%5d | ", line + f->line_delta);
        for (const char *p = ls; p < le; p++) fputc(*p == '\t' ? ' ' : *p, stderr);
        fprintf(stderr, "\n      | %*s", col - 1, "");
        if (use_color()) fprintf(stderr, "%s", color);
        fputc('^', stderr);
        if (use_color()) fprintf(stderr, "\033[0m");
        fputc('\n', stderr);
    }
}

void check_error_limit(void) {
    if (nerrors >= max_errors) {
        fprintf(stderr, "%s: too many errors (%d), stopping\n", progname, nerrors);
        exit(1);
    }
}

void error_at(SrcFile *f, int line, const char *loc, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vdiag(f, line, loc, "error", "\033[31m", fmt, ap);
    va_end(ap);
    nerrors++;
    check_error_limit();
}

/* The position shown for a token: macro-expanded tokens are reported at the outermost
 * macro call, followed by a note naming the macro. */
static Token *report_pos(Token *t) {
    while (t && t->origin) t = t->origin;
    return t;
}

static void tok_diag(Token *tok, const char *kind, const char *color, const char *fmt, va_list ap) {
    Token *p = report_pos(tok);
    if (!p || !p->file) {
        vdiag(NULL, 0, NULL, kind, color, fmt, ap);
        return;
    }
    vdiag(p->file, p->line, p->loc, kind, color, fmt, ap);
    if (p != tok && tok->origin) {
        Token *m = tok;
        while (m->origin && m->origin->origin) m = m->origin;
        fprintf(stderr, "%s:%d: note: in expansion of macro '%.*s'\n", p->file->display,
                p->line + p->file->line_delta, m->origin->len, m->origin->loc);
    }
}

void error_tok(Token *tok, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    tok_diag(tok, "error", "\033[31m", fmt, ap);
    va_end(ap);
    nerrors++;
    check_error_limit();
}

void warn_tok(Token *tok, const char *fmt, ...) {
    if (opt_w) return;
    va_list ap;
    va_start(ap, fmt);
    tok_diag(tok, opt_werror ? "error" : "warning", opt_werror ? "\033[31m" : "\033[35m", fmt, ap);
    va_end(ap);
    if (opt_werror) {
        nerrors++;
        check_error_limit();
    } else {
        nwarnings++;
    }
}

void note_tok(Token *tok, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    tok_diag(tok, "note", "\033[36m", fmt, ap);
    va_end(ap);
}
