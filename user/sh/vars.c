/* vars.c - shell variables, the environment, positional parameters, functions, aliases,
 * and small helpers (growing arrays and strings) used everywhere in the shell.
 *
 * Variables live in a hash table (chained buckets). A variable marked V_EXPORT is part of
 * the environment of commands the shell runs; var_environ() builds that NAME=value array
 * and caches it until a variable changes. "local" saves the old value of a variable on a
 * per-function stack and restores it when the function returns. */
#include "sh.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ---- helpers ------------------------------------------------------------------------------ */
void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) { fputs("sh: out of memory\n", stderr); _exit(2); }
    return p;
}
void *xrealloc(void *p, size_t n) {
    p = realloc(p, n ? n : 1);
    if (!p) { fputs("sh: out of memory\n", stderr); _exit(2); }
    return p;
}
char *xstrdup(const char *s) { return xstrndup(s, strlen(s)); }
char *xstrndup(const char *s, size_t n) {
    char *d = xmalloc(n + 1);
    memcpy(d, s, n);
    d[n] = 0;
    return d;
}

void sv_push(struct strvec *sv, char *s) {
    if (sv->n + 2 > sv->cap) {
        sv->cap = sv->cap ? sv->cap * 2 : 8;
        sv->v = xrealloc(sv->v, sizeof *sv->v * (size_t)sv->cap);
    }
    sv->v[sv->n++] = s;
    sv->v[sv->n] = 0;
}
void sv_free(struct strvec *sv) {
    for (int i = 0; i < sv->n; i++) free(sv->v[i]);
    free(sv->v);
    sv->v = 0;
    sv->n = sv->cap = 0;
}

static void sb_grow(struct strbuf *b, size_t extra) {
    if (b->len + extra + 1 > b->cap) {
        b->cap = (b->len + extra + 1) * 2;
        b->s = xrealloc(b->s, b->cap);
    }
}
void sb_putc(struct strbuf *b, char c) { sb_grow(b, 1); b->s[b->len++] = c; b->s[b->len] = 0; }
void sb_putn(struct strbuf *b, const char *s, size_t n) {
    sb_grow(b, n);
    memcpy(b->s + b->len, s, n);
    b->len += n;
    b->s[b->len] = 0;
}
void sb_puts(struct strbuf *b, const char *s) { sb_putn(b, s, strlen(s)); }
char *sb_take(struct strbuf *b) {
    if (!b->s) sb_puts(b, "");
    char *s = b->s;
    b->s = 0;
    b->len = b->cap = 0;
    return s;
}

/* ---- variables ----------------------------------------------------------------------------- */
#define NBUCKETS 128
struct var {
    char *name, *value;    /* value NULL: declared (e.g. exported) but unset */
    int flags;
    struct var *next;
};
static struct var *table[NBUCKETS];
static char **env_cache;
static int env_dirty = 1;

static unsigned hash(const char *s) {
    unsigned h = 5381;
    while (*s) h = h * 33 + (unsigned char)*s++;
    return h % NBUCKETS;
}

static struct var *lookup(const char *name) {
    for (struct var *v = table[hash(name)]; v; v = v->next)
        if (!strcmp(v->name, name)) return v;
    return 0;
}

static struct var *create(const char *name) {
    struct var *v = lookup(name);
    if (v) return v;
    v = xmalloc(sizeof *v);
    v->name = xstrdup(name);
    v->value = 0;
    v->flags = 0;
    unsigned h = hash(name);
    v->next = table[h];
    table[h] = v;
    return v;
}

const char *var_get(const char *name) {
    struct var *v = lookup(name);
    return v ? v->value : 0;
}

int var_flags(const char *name) {
    struct var *v = lookup(name);
    return v ? v->flags : 0;
}

int var_set(const char *name, const char *value, int flags) {
    struct var *v = create(name);
    if (v->flags & V_READONLY) {
        fprintf(stderr, "sh: %s: readonly variable\n", name);
        return -1;
    }
    char *nv = value ? xstrdup(value) : 0;
    free(v->value);
    v->value = nv;
    v->flags |= flags;
    if (v->flags & V_EXPORT) env_dirty = 1;
    return 0;
}

void var_set_int(const char *name, long n) {
    char buf[32];
    snprintf(buf, sizeof buf, "%ld", n);
    var_set(name, buf, 0);
}

void var_set_flags(const char *name, int flags) {
    struct var *v = create(name);
    v->flags |= flags;
    env_dirty = 1;
}

int var_unset(const char *name) {
    unsigned h = hash(name);
    for (struct var **pp = &table[h]; *pp; pp = &(*pp)->next) {
        struct var *v = *pp;
        if (strcmp(v->name, name)) continue;
        if (v->flags & V_READONLY) {
            fprintf(stderr, "sh: unset: %s: cannot unset: readonly variable\n", name);
            return -1;
        }
        if (v->flags & V_EXPORT) env_dirty = 1;
        *pp = v->next;
        free(v->name);
        free(v->value);
        free(v);
        return 0;
    }
    return 0;
}

void var_import_env(char **envp) {
    for (; envp && *envp; envp++) {
        char *eq = strchr(*envp, '=');
        if (!eq || !is_name(*envp, (size_t)(eq - *envp))) continue;
        char *name = xstrndup(*envp, (size_t)(eq - *envp));
        var_set(name, eq + 1, V_EXPORT);
        free(name);
    }
}

char **var_environ(void) {
    if (!env_dirty && env_cache) return env_cache;
    if (env_cache) {
        for (char **e = env_cache; *e; e++) free(*e);
        free(env_cache);
    }
    int n = 0;
    for (int i = 0; i < NBUCKETS; i++)
        for (struct var *v = table[i]; v; v = v->next)
            if ((v->flags & V_EXPORT) && v->value) n++;
    env_cache = xmalloc(sizeof *env_cache * (size_t)(n + 1));
    n = 0;
    for (int i = 0; i < NBUCKETS; i++)
        for (struct var *v = table[i]; v; v = v->next)
            if ((v->flags & V_EXPORT) && v->value) {
                size_t nl = strlen(v->name), vl = strlen(v->value);
                char *s = xmalloc(nl + vl + 2);
                memcpy(s, v->name, nl);
                s[nl] = '=';
                memcpy(s + nl + 1, v->value, vl + 1);
                env_cache[n++] = s;
            }
    env_cache[n] = 0;
    env_dirty = 0;
    return env_cache;
}

static int cmp_var(const void *a, const void *b) {
    return strcmp((*(struct var *const *)a)->name, (*(struct var *const *)b)->name);
}

/* Print a value so the shell can read it back: 'it'\''s' */
static void print_quoted(const char *s) {
    if (*s && !strpbrk(s, " \t\n'\"\\$`*?[]#~=%|&;<>(){}!")) { fputs(s, stdout); return; }
    putchar('\'');
    for (; *s; s++) {
        if (*s == '\'') fputs("'\\''", stdout);
        else putchar(*s);
    }
    putchar('\'');
}

void var_print(int exported_only) {
    int n = 0;
    for (int i = 0; i < NBUCKETS; i++) for (struct var *v = table[i]; v; v = v->next) n++;
    struct var **all = xmalloc(sizeof *all * (size_t)(n ? n : 1));
    n = 0;
    for (int i = 0; i < NBUCKETS; i++) for (struct var *v = table[i]; v; v = v->next) all[n++] = v;
    qsort(all, (size_t)n, sizeof *all, cmp_var);
    for (int i = 0; i < n; i++) {
        struct var *v = all[i];
        if (exported_only) {
            if (!(v->flags & V_EXPORT)) continue;
            printf("export %s", v->name);
            if (v->value) { putchar('='); print_quoted(v->value); }
            putchar('\n');
        } else if (v->value) {
            printf("%s=", v->name);
            print_quoted(v->value);
            putchar('\n');
        }
    }
    free(all);
}

/* ---- local variables -------------------------------------------------------------------- */
struct saved_var { char *name, *value; int flags, existed; struct saved_var *next; };
struct scope { struct saved_var *saved; struct scope *up; };
static struct scope *scopes;

void var_push_scope(void) {
    struct scope *s = xmalloc(sizeof *s);
    s->saved = 0;
    s->up = scopes;
    scopes = s;
}

void var_pop_scope(void) {
    struct scope *s = scopes;
    if (!s) return;
    scopes = s->up;
    for (struct saved_var *sv = s->saved; sv; ) {
        struct saved_var *next = sv->next;
        struct var *v = lookup(sv->name);
        if (v) v->flags &= ~V_READONLY;
        if (sv->existed) {
            var_set(sv->name, sv->value, 0);
            v = lookup(sv->name);
            if (v) { v->flags = sv->flags; env_dirty = 1; }
        } else {
            var_unset(sv->name);
        }
        free(sv->name);
        free(sv->value);
        free(sv);
        sv = next;
    }
    free(s);
}

int var_make_local(const char *name) {
    if (!scopes) return -1;
    for (struct saved_var *sv = scopes->saved; sv; sv = sv->next)
        if (!strcmp(sv->name, name)) return 0;   /* already local in this function */
    struct saved_var *sv = xmalloc(sizeof *sv);
    struct var *v = lookup(name);
    sv->name = xstrdup(name);
    sv->existed = v != 0;
    sv->value = v && v->value ? xstrdup(v->value) : 0;
    sv->flags = v ? v->flags : 0;
    sv->next = scopes->saved;
    scopes->saved = sv;
    return 0;
}

/* ---- positional parameters ------------------------------------------------------------------ */
struct posparams pos;

void pos_free(struct posparams *p) {
    for (int i = 0; i < p->n; i++) free(p->v[i]);
    free(p->v);
    p->v = 0;
    p->n = 0;
}

void pos_set(int n, char **v) {
    struct posparams np;
    np.n = n;
    np.v = xmalloc(sizeof *np.v * (size_t)(n + 1));
    for (int i = 0; i < n; i++) np.v[i] = xstrdup(v[i]);
    np.v[n] = 0;
    pos_free(&pos);
    pos = np;
}

/* ---- functions and aliases (small linked lists) ------------------------------------------- */
struct func { char *name; struct node *body; struct func *next; };
static struct func *funcs;

struct node *func_get(const char *name) {
    for (struct func *f = funcs; f; f = f->next)
        if (!strcmp(f->name, name)) return f->body;
    return 0;
}

void func_set(const char *name, struct node *body) {
    for (struct func *f = funcs; f; f = f->next)
        if (!strcmp(f->name, name)) {
            /* The old body may be running right now (a function redefining itself): then
             * it is left alone (a small leak) rather than freed. */
            if (!func_running(f->body)) node_free(f->body);
            f->body = body;
            return;
        }
    struct func *f = xmalloc(sizeof *f);
    f->name = xstrdup(name);
    f->body = body;
    f->next = funcs;
    funcs = f;
}

int func_unset(const char *name) {
    for (struct func **pp = &funcs; *pp; pp = &(*pp)->next)
        if (!strcmp((*pp)->name, name)) {
            struct func *f = *pp;
            *pp = f->next;
            free(f->name);
            if (!func_running(f->body)) node_free(f->body);
            free(f);
            return 0;
        }
    return -1;
}

void func_print(const char *name) {
    if (func_get(name)) printf("%s is a function\n", name);
}

void func_list(void (*fn)(const char *, void *), void *arg) {
    for (struct func *f = funcs; f; f = f->next) fn(f->name, arg);
}

struct alias { char *name, *value; struct alias *next; };
static struct alias *aliases;

const char *alias_get(const char *name) {
    for (struct alias *a = aliases; a; a = a->next)
        if (!strcmp(a->name, name)) return a->value;
    return 0;
}

void alias_set(const char *name, const char *value) {
    for (struct alias *a = aliases; a; a = a->next)
        if (!strcmp(a->name, name)) {
            free(a->value);
            a->value = xstrdup(value);
            return;
        }
    struct alias *a = xmalloc(sizeof *a);
    a->name = xstrdup(name);
    a->value = xstrdup(value);
    a->next = aliases;
    aliases = a;
}

int alias_unset(const char *name) {
    for (struct alias **pp = &aliases; *pp; pp = &(*pp)->next)
        if (!strcmp((*pp)->name, name)) {
            struct alias *a = *pp;
            *pp = a->next;
            free(a->name);
            free(a->value);
            free(a);
            return 0;
        }
    return -1;
}

static void print_alias(struct alias *a) {
    printf("alias %s=", a->name);
    print_quoted(a->value);
    putchar('\n');
}

void alias_print(const char *name) {
    if (name) {
        for (struct alias *a = aliases; a; a = a->next)
            if (!strcmp(a->name, name)) { print_alias(a); return; }
        return;
    }
    /* sorted listing */
    int n = 0;
    for (struct alias *a = aliases; a; a = a->next) n++;
    struct alias **v = xmalloc(sizeof *v * (size_t)(n ? n : 1));
    n = 0;
    for (struct alias *a = aliases; a; a = a->next) v[n++] = a;
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && strcmp(v[j - 1]->name, v[j]->name) > 0; j--) {
            struct alias *t = v[j]; v[j] = v[j - 1]; v[j - 1] = t;
        }
    for (int i = 0; i < n; i++) print_alias(v[i]);
    free(v);
}

void alias_list(void (*fn)(const char *, void *), void *arg) {
    for (struct alias *a = aliases; a; a = a->next) fn(a->name, arg);
}
