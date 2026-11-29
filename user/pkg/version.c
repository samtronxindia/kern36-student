/* version.c - package versions and dependency expressions.
 *
 * A version is  [EPOCH:]UPSTREAM[-REVISION]  (the Debian scheme):
 *   EPOCH     decimal number, default 0. Compared first, numerically. Used when the
 *             upstream numbering changes in a way that would otherwise sort backwards.
 *   UPSTREAM  starts with a digit; letters, digits and . + ~
 *   REVISION  after the LAST '-': the packaging revision (default "", which equals "0").
 * UPSTREAM and REVISION are compared with the same algorithm: split into alternating runs
 * of non-digits and digits; non-digit runs compare character by character where '~' sorts
 * before everything (even the end of the string), then the end, then letters, then the other
 * characters; digit runs compare numerically. So
 *     1.0~rc1 < 1.0 < 1.0a < 1.0+fix < 1.0.1 < 1.2 < 1.10 < 1:0.1
 * Dependency expressions: "a (>= 1.0), b | c (<< 2)" with operators << <= = >= >>. */
#include "pkgcore.h"
#include <stdlib.h>
#include <string.h>

static int is_digit(int c) { return c >= '0' && c <= '9'; }
static int is_alpha(int c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
static int ver_char_ok(int c) { return is_digit(c) || is_alpha(c) || c == '.' || c == '+' || c == '~'; }

struct ver { unsigned long epoch; char *up, *rev; };

static int ver_split(const char *v, struct ver *out) {
    const char *colon = strchr(v, ':');
    out->epoch = 0;
    if (colon) {
        if (colon == v || colon - v > 9) return -1;
        for (const char *p = v; p < colon; p++) if (!is_digit(*p)) return -1;
        out->epoch = strtoul(v, 0, 10);
        v = colon + 1;
    }
    const char *dash = strrchr(v, '-');
    out->up = dash ? xstrndup(v, (size_t)(dash - v)) : xstrdup(v);
    out->rev = xstrdup(dash ? dash + 1 : "");
    return 0;
}

int ver_valid(const char *v) {
    if (!v || !*v || strlen(v) > 128) return 0;
    struct ver x;
    if (ver_split(v, &x) < 0) return 0;
    int ok = is_digit(x.up[0]);
    for (const char *p = x.up; ok && *p; p++) ok = ver_char_ok(*p);
    const char *dash = strrchr(v, '-');
    if (ok && dash && !x.rev[0]) ok = 0;           /* "1.0-" */
    for (const char *p = x.rev; ok && *p; p++) ok = ver_char_ok(*p);
    free(x.up); free(x.rev);
    return ok;
}

static int order(int c) {
    if (c == '~') return -1;
    if (is_digit(c) || c == 0) return 0;
    if (is_alpha(c)) return c;
    return c + 256;
}

/* The Debian comparison of one part (upstream or revision). */
static int part_cmp(const char *a, const char *b) {
    while (*a || *b) {
        while ((*a && !is_digit(*a)) || (*b && !is_digit(*b))) {
            int ca = order(*a), cb = order(*b);
            if (ca != cb) return ca - cb;
            if (*a) a++;
            if (*b) b++;
        }
        while (*a == '0') a++;
        while (*b == '0') b++;
        int first = 0;
        while (is_digit(*a) && is_digit(*b)) {
            if (!first) first = *a - *b;
            a++; b++;
        }
        if (is_digit(*a)) return 1;              /* a has more digits: bigger */
        if (is_digit(*b)) return -1;
        if (first) return first;
    }
    return 0;
}

int ver_cmp(const char *a, const char *b) {
    struct ver x, y;
    if (ver_split(a, &x) < 0) { x.epoch = 0; x.up = xstrdup(a); x.rev = xstrdup(""); }
    if (ver_split(b, &y) < 0) { y.epoch = 0; y.up = xstrdup(b); y.rev = xstrdup(""); }
    int r;
    if (x.epoch != y.epoch) r = x.epoch < y.epoch ? -1 : 1;
    else if ((r = part_cmp(x.up, y.up)) == 0) r = part_cmp(x.rev, y.rev);
    free(x.up); free(x.rev); free(y.up); free(y.rev);
    return r < 0 ? -1 : r > 0;
}

const char *relop_str(enum relop op) {
    switch (op) {
    case REL_LT: return "<<";
    case REL_LE: return "<=";
    case REL_EQ: return "=";
    case REL_GE: return ">=";
    case REL_GT: return ">>";
    default: return "";
    }
}

int relop_holds(const char *have, enum relop op, const char *want) {
    if (op == REL_ANY) return 1;
    int c = ver_cmp(have, want);
    switch (op) {
    case REL_LT: return c < 0;
    case REL_LE: return c <= 0;
    case REL_EQ: return c == 0;
    case REL_GE: return c >= 0;
    case REL_GT: return c > 0;
    default: return 0;
    }
}

int pkg_name_valid(const char *n) {
    size_t l = strlen(n);
    if (l < 1 || l > 64) return 0;
    if (!is_digit(n[0]) && !(n[0] >= 'a' && n[0] <= 'z')) return 0;
    for (; *n; n++)
        if (!is_digit(*n) && !(*n >= 'a' && *n <= 'z') && *n != '+' && *n != '-' && *n != '.') return 0;
    return 1;
}

static const char *skip_ws(const char *s) { while (*s == ' ' || *s == '\t' || *s == '\n') s++; return s; }

static int parse_atom(const char **sp, struct dep_atom *a, char *err, size_t errlen) {
    const char *s = skip_ws(*sp);
    const char *st = s;
    while (*s && *s != ' ' && *s != '\t' && *s != '\n' && *s != '(' && *s != ',' && *s != '|') s++;
    a->name = xstrndup(st, (size_t)(s - st));
    a->op = REL_ANY;
    a->ver = 0;
    if (!pkg_name_valid(a->name)) {
        snprintf(err, errlen, "bad package name '%s'", a->name);
        return -1;
    }
    s = skip_ws(s);
    if (*s == '(') {
        s = skip_ws(s + 1);
        if (!strncmp(s, "<<", 2)) { a->op = REL_LT; s += 2; }
        else if (!strncmp(s, "<=", 2)) { a->op = REL_LE; s += 2; }
        else if (!strncmp(s, ">=", 2)) { a->op = REL_GE; s += 2; }
        else if (!strncmp(s, ">>", 2)) { a->op = REL_GT; s += 2; }
        else if (*s == '=') { a->op = REL_EQ; s += 1; }
        else {
            snprintf(err, errlen, "bad version relation after '%s' (use <<, <=, =, >= or >>)", a->name);
            return -1;
        }
        s = skip_ws(s);
        const char *vs = s;
        while (*s && *s != ')' && *s != ' ' && *s != '\t') s++;
        a->ver = xstrndup(vs, (size_t)(s - vs));
        s = skip_ws(s);
        if (*s != ')') { snprintf(err, errlen, "missing ')' after '%s'", a->name); return -1; }
        s++;
        if (!ver_valid(a->ver)) { snprintf(err, errlen, "bad version '%s' for '%s'", a->ver, a->name); return -1; }
    }
    *sp = skip_ws(s);
    return 0;
}

static void atom_free(struct dep_atom *a) { free(a->name); free(a->ver); }

void deplist_free(struct deplist *l) {
    for (size_t i = 0; i < l->n; i++) {
        for (size_t j = 0; j < l->d[i].nalt; j++) atom_free(&l->d[i].alt[j]);
        free(l->d[i].alt);
    }
    free(l->d);
    l->d = 0; l->n = 0;
}

int deplist_parse(const char *s, int allow_alt, struct deplist *out, char *err, size_t errlen) {
    out->d = 0; out->n = 0;
    if (!s) return 0;
    s = skip_ws(s);
    if (!*s) return 0;
    for (;;) {
        struct dep d = { 0, 0 };
        for (;;) {
            d.alt = xrealloc(d.alt, (d.nalt + 1) * sizeof *d.alt);
            if (parse_atom(&s, &d.alt[d.nalt], err, errlen) < 0) {
                d.nalt++;
                out->d = xrealloc(out->d, (out->n + 1) * sizeof *out->d);
                out->d[out->n++] = d;
                deplist_free(out);
                return -1;
            }
            d.nalt++;
            if (*s != '|') break;
            if (!allow_alt) {
                snprintf(err, errlen, "alternatives ('|') are not allowed here");
                out->d = xrealloc(out->d, (out->n + 1) * sizeof *out->d);
                out->d[out->n++] = d;
                deplist_free(out);
                return -1;
            }
            s++;
        }
        out->d = xrealloc(out->d, (out->n + 1) * sizeof *out->d);
        out->d[out->n++] = d;
        if (!*s) return 0;
        if (*s != ',') {
            snprintf(err, errlen, "unexpected '%c' in dependency list", *s);
            deplist_free(out);
            return -1;
        }
        s = skip_ws(s + 1);
    }
}

char *dep_atom_str(const struct dep_atom *a) {
    if (a->op == REL_ANY) return xstrdup(a->name);
    return xasprintf("%s (%s %s)", a->name, relop_str(a->op), a->ver);
}

char *dep_str(const struct dep *d) {
    struct buf b = { 0 };
    for (size_t i = 0; i < d->nalt; i++) {
        char *s = dep_atom_str(&d->alt[i]);
        if (i) buf_puts(&b, " | ");
        buf_puts(&b, s);
        free(s);
    }
    return buf_cstr(&b);
}
