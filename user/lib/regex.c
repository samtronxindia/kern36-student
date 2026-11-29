/* regex.c - regular expressions by Thompson's construction and a Pike-style NFA
 * simulation (see "Regular Expression Matching Can Be Simple And Fast", Russ Cox).
 *
 * 1. parse:   pattern -> syntax tree (struct rnode), one function per precedence level:
 *             alternation  ->  concatenation  ->  repetition (* + ? {n,m})  ->  atom
 * 2. compile: tree -> a little program for an NFA "machine" with instructions
 *               CHAR c   SET bits   ANY   SPLIT x,y   JMP x   ASSERT kind   MATCH
 * 3. run:     keep the SET of machine states reachable after each character (a list of
 *             program counters, each at most once), advancing all of them in lock-step.
 *             A text of n characters costs O(n * program size); there is no backtracking,
 *             so no pattern can make it take exponential time. */
#include "regex.h"
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdio.h>
#include <stdint.h>

/* ---- syntax tree ---------------------------------------------------------------------- */
enum { A_CHAR, A_ANY, A_SET, A_ASSERT, A_CAT, A_ALT, A_STAR, A_PLUS, A_QUEST, A_REP, A_EMPTY };
enum { AS_BOL, AS_EOL, AS_WORDB, AS_NWORDB, AS_WBEG, AS_WEND };

struct rnode {
    int type;
    int c;                 /* A_CHAR: the character; A_ASSERT: the kind */
    int min, max;          /* A_REP (max -1 = unbounded) */
    uint8_t set[32];       /* A_SET */
    struct rnode *a, *b;
};

struct parser {
    const char *p;
    int ere, icase;
    const char *err;
    int depth;
};

static struct rnode *mk(int type) {
    struct rnode *n = calloc(1, sizeof *n);
    if (n) n->type = type;
    return n;
}

static void tree_free(struct rnode *n) {
    if (!n) return;
    tree_free(n->a);
    tree_free(n->b);
    free(n);
}

static void set_add(uint8_t *s, int c) { s[(unsigned char)c >> 3] |= (uint8_t)(1u << ((unsigned char)c & 7)); }
static int set_has(const uint8_t *s, int c) { return (s[(unsigned char)c >> 3] >> ((unsigned char)c & 7)) & 1; }

static int is_word(int c) { return isalnum(c) || c == '_'; }

static int add_class(uint8_t *set, const char *name, size_t len) {
    static const struct { const char *n; int (*f)(int); } cl[] = {
        { "alpha", isalpha }, { "digit", isdigit }, { "alnum", isalnum }, { "upper", isupper },
        { "lower", islower }, { "space", isspace }, { "blank", isblank }, { "punct", ispunct },
        { "print", isprint }, { "graph", isgraph }, { "cntrl", iscntrl }, { "xdigit", isxdigit }, { 0, 0 } };
    for (int i = 0; cl[i].n; i++)
        if (strlen(cl[i].n) == len && !strncmp(cl[i].n, name, len)) {
            for (int c = 1; c < 256; c++) if (cl[i].f(c)) set_add(set, c);
            return 0;
        }
    return -1;
}

/* After '[': a bracket expression. */
static struct rnode *parse_bracket(struct parser *ps) {
    struct rnode *n = mk(A_SET);
    if (!n) return 0;
    int neg = 0;
    if (*ps->p == '^') { neg = 1; ps->p++; }
    int first = 1;
    while (*ps->p && (first || *ps->p != ']')) {
        first = 0;
        if (ps->p[0] == '[' && (ps->p[1] == ':' || ps->p[1] == '=' || ps->p[1] == '.')) {
            char kind = ps->p[1];
            const char *e = strchr(ps->p + 2, kind);
            if (e && e[1] == ']') {
                if (kind == ':') {
                    if (add_class(n->set, ps->p + 2, (size_t)(e - ps->p - 2)) < 0) { ps->err = "invalid character class"; free(n); return 0; }
                } else {
                    for (const char *q = ps->p + 2; q < e; q++) set_add(n->set, *q);
                }
                ps->p = e + 2;
                continue;
            }
        }
        int lo = (unsigned char)*ps->p++;
        int hi = lo;
        if (ps->p[0] == '-' && ps->p[1] && ps->p[1] != ']') {
            hi = (unsigned char)ps->p[1];
            ps->p += 2;
            if (hi < lo) { ps->err = "invalid range end"; free(n); return 0; }
        }
        for (int c = lo; c <= hi; c++) set_add(n->set, c);
    }
    if (*ps->p != ']') { ps->err = "unmatched [ or [^"; free(n); return 0; }
    ps->p++;
    if (ps->icase)
        for (int c = 0; c < 256; c++)
            if (set_has(n->set, c)) { set_add(n->set, tolower(c)); set_add(n->set, toupper(c)); }
    if (neg) {
        for (int i = 0; i < 32; i++) n->set[i] = (uint8_t)~n->set[i];
        n->set[1] &= (uint8_t)~(1u << 2); /* '\n' never matches */
        n->set[0] &= (uint8_t)~1u;        /* nor NUL */
    }
    return n;
}

static struct rnode *parse_alt(struct parser *ps);

static struct rnode *char_node(struct parser *ps, int c) {
    if (ps->icase && isalpha(c)) {
        struct rnode *n = mk(A_SET);
        if (n) { set_add(n->set, tolower(c)); set_add(n->set, toupper(c)); }
        return n;
    }
    struct rnode *n = mk(A_CHAR);
    if (n) n->c = c;
    return n;
}

static struct rnode *class_node(int (*f)(int), int neg) {
    struct rnode *n = mk(A_SET);
    if (!n) return 0;
    for (int c = 1; c < 256; c++) if ((f(c) != 0) != neg && c != '\n') set_add(n->set, c);
    return n;
}

static int is_space_c(int c) { return isspace(c); }

/* Is the parser at the end of a branch (for BRE '$' handling)? */
static int at_branch_end(struct parser *ps) {
    const char *p = ps->p;
    if (!*p) return 1;
    if (ps->ere) return *p == '|' || *p == ')';
    return p[0] == '\\' && (p[1] == '|' || p[1] == ')');
}

static struct rnode *parse_atom(struct parser *ps, int at_start) {
    const char *p = ps->p;
    int c = (unsigned char)*p;
    if (ps->ere ? c == '(' : (c == '\\' && p[1] == '(')) {
        ps->p += ps->ere ? 1 : 2;
        if (++ps->depth > 200) { ps->err = "pattern nested too deeply"; return 0; }
        struct rnode *n = parse_alt(ps);
        ps->depth--;
        if (!n) return 0;
        if (ps->ere ? *ps->p != ')' : (ps->p[0] != '\\' || ps->p[1] != ')')) {
            ps->err = "unmatched ( or \\(";
            tree_free(n);
            return 0;
        }
        ps->p += ps->ere ? 1 : 2;
        return n;
    }
    if (c == '.') { ps->p++; return mk(A_ANY); }
    if (c == '[') { ps->p++; return parse_bracket(ps); }
    if (c == '^' && (ps->ere || at_start)) {
        ps->p++;
        struct rnode *n = mk(A_ASSERT);
        if (n) n->c = AS_BOL;
        return n;
    }
    if (c == '$') {
        ps->p++;
        if (ps->ere || at_branch_end(ps)) {
            struct rnode *n = mk(A_ASSERT);
            if (n) n->c = AS_EOL;
            return n;
        }
        return char_node(ps, '$');
    }
    if (c == '\\') {
        int d = (unsigned char)p[1];
        if (!d) { ps->err = "trailing backslash (\\)"; return 0; }
        ps->p += 2;
        switch (d) {
        case 'w': { struct rnode *n = class_node(isalnum, 0); if (n) set_add(n->set, '_'); return n; }
        case 'W': {
            struct rnode *n = mk(A_SET);
            if (!n) return 0;
            for (int k = 1; k < 256; k++)
                if (!is_word(k) && k != '\n') set_add(n->set, k);
            return n;
        }
        case 's': return class_node(is_space_c, 0);
        case 'S': return class_node(is_space_c, 1);
        case '<': case '>': case 'b': case 'B': {
            struct rnode *n = mk(A_ASSERT);
            if (n) n->c = d == '<' ? AS_WBEG : d == '>' ? AS_WEND : d == 'b' ? AS_WORDB : AS_NWORDB;
            return n;
        }
        }
        if (d >= '1' && d <= '9') { ps->err = "back-references are not supported"; return 0; }
        return char_node(ps, d);
    }
    if (!c) { ps->err = "unexpected end of pattern"; return 0; }
    ps->p++;
    return char_node(ps, c);
}

/* {n}, {n,}, {n,m} (ERE) or \{...\} (BRE). Returns 1 if one was parsed. */
static int parse_interval(struct parser *ps, int *min, int *max) {
    const char *p = ps->p;
    if (ps->ere) { if (*p != '{') return 0; p++; }
    else { if (p[0] != '\\' || p[1] != '{') return 0; p += 2; }
    if (!isdigit((unsigned char)*p)) {
        if (ps->ere) return 0;   /* GNU: a '{' that does not start an interval is literal */
        ps->err = "invalid content of \\{\\}";
        return -1;
    }
    int lo = 0, hi;
    while (isdigit((unsigned char)*p)) lo = lo * 10 + (*p++ - '0');
    hi = lo;
    if (*p == ',') {
        p++;
        if (isdigit((unsigned char)*p)) { hi = 0; while (isdigit((unsigned char)*p)) hi = hi * 10 + (*p++ - '0'); }
        else hi = -1;
    }
    if (ps->ere ? *p != '}' : (p[0] != '\\' || p[1] != '}')) {
        if (ps->ere) return 0;
        ps->err = "unmatched \\{";
        return -1;
    }
    p += ps->ere ? 1 : 2;
    if (lo > 255 || hi > 255 || (hi >= 0 && hi < lo)) { ps->err = "invalid repetition count"; return -1; }
    *min = lo;
    *max = hi;
    ps->p = p;
    return 1;
}

static struct rnode *parse_piece(struct parser *ps, int at_start) {
    /* In BRE a '*' at the start of an expression is an ordinary character. */
    struct rnode *n;
    if (!ps->ere && at_start && *ps->p == '*') { ps->p++; n = char_node(ps, '*'); }
    else n = parse_atom(ps, at_start);
    if (!n) return 0;
    for (;;) {
        const char *p = ps->p;
        int type = -1, min = 0, max = 0;
        if (*p == '*') { type = A_STAR; ps->p++; }
        else if (ps->ere && *p == '+') { type = A_PLUS; ps->p++; }
        else if (ps->ere && *p == '?') { type = A_QUEST; ps->p++; }
        else if (!ps->ere && p[0] == '\\' && p[1] == '+') { type = A_PLUS; ps->p += 2; }
        else if (!ps->ere && p[0] == '\\' && p[1] == '?') { type = A_QUEST; ps->p += 2; }
        else {
            int r = parse_interval(ps, &min, &max);
            if (r < 0) { tree_free(n); return 0; }
            if (r == 1) type = A_REP;
        }
        if (type < 0) return n;
        if (n->type == A_ASSERT) continue;   /* ^* : repetition of an anchor means nothing */
        struct rnode *r = mk(type);
        if (!r) { tree_free(n); return 0; }
        r->a = n;
        r->min = min;
        r->max = max;
        n = r;
    }
}

static int at_branch_stop(struct parser *ps) {
    const char *p = ps->p;
    if (!*p) return 1;
    if (ps->ere) return *p == '|' || (*p == ')' && ps->depth > 0);
    return p[0] == '\\' && (p[1] == '|' || (p[1] == ')' && ps->depth > 0));
}

static struct rnode *parse_cat(struct parser *ps) {
    struct rnode *left = 0;
    int at_start = 1;
    while (!at_branch_stop(ps)) {
        struct rnode *n = parse_piece(ps, at_start);
        if (!n) { tree_free(left); return 0; }
        at_start = n->type == A_ASSERT && n->c == AS_BOL && !ps->ere;
        if (!left) left = n;
        else {
            struct rnode *c = mk(A_CAT);
            if (!c) { tree_free(left); tree_free(n); return 0; }
            c->a = left;
            c->b = n;
            left = c;
        }
    }
    return left ? left : mk(A_EMPTY);
}

static struct rnode *parse_alt(struct parser *ps) {
    struct rnode *left = parse_cat(ps);
    while (left) {
        const char *p = ps->p;
        if (ps->ere ? *p == '|' : (p[0] == '\\' && p[1] == '|')) ps->p += ps->ere ? 1 : 2;
        else break;
        struct rnode *right = parse_cat(ps);
        if (!right) { tree_free(left); return 0; }
        struct rnode *a = mk(A_ALT);
        if (!a) { tree_free(left); tree_free(right); return 0; }
        a->a = left;
        a->b = right;
        left = a;
    }
    return left;
}

/* ---- compilation ---------------------------------------------------------------------- */
enum { I_CHAR, I_SET, I_ANY, I_SPLIT, I_JMP, I_ASSERT, I_MATCH };

struct inst { int op, x, y; };   /* I_CHAR: x = char; I_SET: x = set index; SPLIT/JMP: targets */

struct re {
    struct inst *prog;
    int n, cap;
    uint8_t (*sets)[32];
    int nsets, capsets;
    int bol_anchored;   /* the pattern starts with ^ (only position 0 can match) */
    int first_char;     /* every match starts with this character, or -1 */
};

static int emit(struct re *re, int op, int x, int y) {
    if (re->n == re->cap) {
        re->cap = re->cap ? re->cap * 2 : 64;
        struct inst *np = realloc(re->prog, sizeof *np * (size_t)re->cap);
        if (!np) return -1;
        re->prog = np;
    }
    re->prog[re->n].op = op;
    re->prog[re->n].x = x;
    re->prog[re->n].y = y;
    return re->n++;
}

static int add_set(struct re *re, const uint8_t *set) {
    if (re->nsets == re->capsets) {
        re->capsets = re->capsets ? re->capsets * 2 : 8;
        void *ns = realloc(re->sets, sizeof *re->sets * (size_t)re->capsets);
        if (!ns) return -1;
        re->sets = ns;
    }
    memcpy(re->sets[re->nsets], set, 32);
    return re->nsets++;
}

static int compile(struct re *re, const struct rnode *n) {
    int l1, l2;
    if (re->n > 200000) return -1;   /* refuse absurdly large programs ({255}{255}...) */
    switch (n->type) {
    case A_EMPTY: return 0;
    case A_CHAR: return emit(re, I_CHAR, n->c, 0) < 0 ? -1 : 0;
    case A_ANY: return emit(re, I_ANY, 0, 0) < 0 ? -1 : 0;
    case A_SET: { int s = add_set(re, n->set); return s < 0 || emit(re, I_SET, s, 0) < 0 ? -1 : 0; }
    case A_ASSERT: return emit(re, I_ASSERT, n->c, 0) < 0 ? -1 : 0;
    case A_CAT: return compile(re, n->a) < 0 || compile(re, n->b) < 0 ? -1 : 0;
    case A_ALT:
        /* SPLIT L1, L2;  L1: a;  JMP L3;  L2: b;  L3: */
        if ((l1 = emit(re, I_SPLIT, 0, 0)) < 0) return -1;
        re->prog[l1].x = re->n;
        if (compile(re, n->a) < 0 || (l2 = emit(re, I_JMP, 0, 0)) < 0) return -1;
        re->prog[l1].y = re->n;
        if (compile(re, n->b) < 0) return -1;
        re->prog[l2].x = re->n;
        return 0;
    case A_STAR:
        /* L1: SPLIT L2, L3;  L2: a;  JMP L1;  L3: */
        if ((l1 = emit(re, I_SPLIT, 0, 0)) < 0) return -1;
        re->prog[l1].x = re->n;
        if (compile(re, n->a) < 0 || emit(re, I_JMP, l1, 0) < 0) return -1;
        re->prog[l1].y = re->n;
        return 0;
    case A_PLUS:
        /* L1: a;  SPLIT L1, L3;  L3: */
        l1 = re->n;
        if (compile(re, n->a) < 0 || (l2 = emit(re, I_SPLIT, l1, 0)) < 0) return -1;
        re->prog[l2].y = re->n;
        return 0;
    case A_QUEST:
        /* SPLIT L1, L2;  L1: a;  L2: */
        if ((l1 = emit(re, I_SPLIT, 0, 0)) < 0) return -1;
        re->prog[l1].x = re->n;
        if (compile(re, n->a) < 0) return -1;
        re->prog[l1].y = re->n;
        return 0;
    case A_REP: {
        /* a{n,m} = a a ... a (n times) followed by (m - n) optional copies, or a* if m is
         * unbounded */
        for (int i = 0; i < n->min; i++) if (compile(re, n->a) < 0) return -1;
        if (n->max < 0) {
            struct rnode star = { A_STAR, 0, 0, 0, { 0 }, n->a, 0 };
            return compile(re, &star);
        }
        for (int i = n->min; i < n->max; i++) {
            struct rnode q = { A_QUEST, 0, 0, 0, { 0 }, n->a, 0 };
            if (compile(re, &q) < 0) return -1;
        }
        return 0;
    }
    }
    return -1;
}

/* Does the tree start with ^ on every path? Which character must every match start with? */
static int starts_with_bol(const struct rnode *n) {
    if (!n) return 0;
    if (n->type == A_ASSERT) return n->c == AS_BOL;
    if (n->type == A_CAT) return starts_with_bol(n->a);
    if (n->type == A_ALT) return starts_with_bol(n->a) && starts_with_bol(n->b);
    return 0;
}

static int first_char(const struct rnode *n) {
    if (!n) return -1;
    if (n->type == A_CHAR) return n->c;
    if (n->type == A_CAT) return first_char(n->a);
    if (n->type == A_PLUS) return first_char(n->a);
    if (n->type == A_REP && n->min > 0) return first_char(n->a);
    return -1;
}

struct re *re_compile(const char *pattern, int flags, char *err, size_t errcap) {
    struct parser ps = { pattern, (flags & RE_EXTENDED) != 0, (flags & RE_ICASE) != 0, 0, 0 };
    struct rnode *tree = parse_alt(&ps);
    if (tree && *ps.p) {
        ps.err = ps.ere ? "unmatched ) or \\)" : "unmatched \\)";
        tree_free(tree);
        tree = 0;
    }
    if (!tree) {
        snprintf(err, errcap, "%s", ps.err ? ps.err : "out of memory");
        return 0;
    }
    struct re *re = calloc(1, sizeof *re);
    if (!re || compile(re, tree) < 0 || emit(re, I_MATCH, 0, 0) < 0) {
        snprintf(err, errcap, "pattern too large or out of memory");
        tree_free(tree);
        re_free(re);
        return 0;
    }
    re->bol_anchored = starts_with_bol(tree);
    re->first_char = first_char(tree);
    tree_free(tree);
    return re;
}

void re_free(struct re *re) {
    if (!re) return;
    free(re->prog);
    free(re->sets);
    free(re);
}

/* ---- the NFA simulation -------------------------------------------------------------- */
struct list { int *pc; int n; };

struct run {
    const struct re *re;
    const char *s;
    size_t len;
    unsigned *mark;      /* mark[pc] == gen: pc is already in the list being built */
    unsigned gen;
    struct list cur, next;
};

static int assert_ok(int kind, const char *s, size_t len, size_t pos) {
    int before = pos > 0 && is_word((unsigned char)s[pos - 1]);
    int after = pos < len && is_word((unsigned char)s[pos]);
    switch (kind) {
    case AS_BOL: return pos == 0;
    case AS_EOL: return pos == len;
    case AS_WORDB: return before != after;
    case AS_NWORDB: return before == after;
    case AS_WBEG: return !before && after;
    case AS_WEND: return before && !after;
    }
    return 0;
}

/* Add pc to list l, following JMP/SPLIT/ASSERT (which consume no input) right away. */
static void add(struct run *r, struct list *l, int pc, size_t pos) {
    if (r->mark[pc] == r->gen) return;
    r->mark[pc] = r->gen;
    const struct inst *in = &r->re->prog[pc];
    switch (in->op) {
    case I_JMP: add(r, l, in->x, pos); return;
    case I_SPLIT: add(r, l, in->x, pos); add(r, l, in->y, pos); return;
    case I_ASSERT: if (assert_ok(in->x, r->s, r->len, pos)) add(r, l, pc + 1, pos); return;
    }
    l->pc[l->n++] = pc;
}

static int run_init(struct run *r, const struct re *re, const char *s, size_t len) {
    r->re = re;
    r->s = s;
    r->len = len;
    r->mark = calloc((size_t)re->n, sizeof *r->mark);
    r->cur.pc = malloc(sizeof(int) * (size_t)re->n);
    r->next.pc = malloc(sizeof(int) * (size_t)re->n);
    r->gen = 0;
    if (!r->mark || !r->cur.pc || !r->next.pc) {
        free(r->mark); free(r->cur.pc); free(r->next.pc);
        return -1;
    }
    return 0;
}

static void run_done(struct run *r) { free(r->mark); free(r->cur.pc); free(r->next.pc); }

static int step_matches(const struct re *re, const struct inst *in, unsigned char c) {
    switch (in->op) {
    case I_CHAR: return c == in->x;
    case I_ANY: return c != '\n';
    case I_SET: return set_has(re->sets[in->x], c);
    }
    return 0;
}

/* Simulate from `start`. Records match ends (longest first if collecting) in ends[].
 * unanchored: also start a new thread at every later position (for re_match_any). */
static int simulate(struct run *r, size_t start, int unanchored, size_t *ends, int max) {
    int nends = 0;
    r->cur.n = 0;
    r->gen++;
    add(r, &r->cur, 0, start);
    for (size_t pos = start;; pos++) {
        for (int i = 0; i < r->cur.n; i++)
            if (r->re->prog[r->cur.pc[i]].op == I_MATCH) {
                if (unanchored) return 1;
                if (nends < max) ends[nends++] = pos;
                else ends[max - 1] = pos;
                break;
            }
        if (pos >= r->len) break;
        if (!r->cur.n && (!unanchored || r->re->bol_anchored)) break;
        unsigned char c = (unsigned char)r->s[pos];
        r->next.n = 0;
        r->gen++;
        for (int i = 0; i < r->cur.n; i++) {
            const struct inst *in = &r->re->prog[r->cur.pc[i]];
            if (step_matches(r->re, in, c)) add(r, &r->next, r->cur.pc[i] + 1, pos + 1);
        }
        if (unanchored && !r->re->bol_anchored) add(r, &r->next, 0, pos + 1);
        struct list t = r->cur;
        r->cur = r->next;
        r->next = t;
    }
    /* ends were recorded shortest first; reverse to longest first */
    for (int i = 0; i < nends / 2; i++) { size_t t = ends[i]; ends[i] = ends[nends - 1 - i]; ends[nends - 1 - i] = t; }
    return nends;
}

int re_match_any(const struct re *re, const char *s, size_t len) {
    struct run r;
    if (run_init(&r, re, s, len) < 0) return 0;
    int m = simulate(&r, 0, 1, 0, 0);
    run_done(&r);
    return m;
}

int re_match_ends(const struct re *re, const char *s, size_t len, size_t start, size_t *ends, int max) {
    struct run r;
    if (run_init(&r, re, s, len) < 0) return 0;
    int n = simulate(&r, start, 0, ends, max);
    run_done(&r);
    return n;
}

int re_search(const struct re *re, const char *s, size_t len, size_t from, size_t *ms, size_t *me) {
    struct run r;
    if (run_init(&r, re, s, len) < 0) return 0;
    int found = 0;
    for (size_t st = from; st <= len; st++) {
        if (re->bol_anchored && st > 0) break;
        if (re->first_char >= 0) {
            const char *q = memchr(s + st, re->first_char, len - st);
            if (!q) break;
            st = (size_t)(q - s);
        }
        size_t ends[1];
        /* keep only the latest (longest) end: max 1, overwritten as matches extend */
        int n = simulate(&r, st, 0, ends, 1);
        if (n) { *ms = st; *me = ends[0]; found = 1; break; }
    }
    run_done(&r);
    return found;
}
