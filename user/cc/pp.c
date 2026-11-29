/* pp.c - the C preprocessor (C11 6.10), working on token lists.
 *
 * Macro expansion uses the "hide set" algorithm (Dave Prosser's, described in the C
 * standard committee papers and in many compiler texts): every token carries the set of
 * macro names whose expansion produced it, and a macro name is not expanded again inside
 * its own expansion. For a function-like macro the hide set of the result is
 * (hide set of the name) intersected with (hide set of the closing parenthesis) plus the
 * macro's own name. Arguments are macro-expanded before substitution unless they are
 * operands of # or ##.
 *
 * Directives handled: #include (quoted, angle, computed), #define (object and function
 * like, variadic with __VA_ARGS__, named variadic "args...", __VA_OPT__, # and ##, the
 * GNU ", ## __VA_ARGS__" comma elision), #undef, #if/#ifdef/#ifndef/#elif/#else/#endif,
 * #error, #warning, #line, #pragma (once; others ignored), the null directive, and
 * _Pragma("..."). Predefined: __FILE__, __LINE__, __DATE__, __TIME__, __COUNTER__,
 * __BASE_FILE__, __INCLUDE_LEVEL__, plus the target macros set up in pp_init(). */
#include "cc.h"
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

struct Hideset {
    Hideset *next;
    const char *name;
    int len;
};

typedef struct Macro Macro;
typedef Token *BuiltinFn(Token *tok, Token **rest);
struct Macro {
    char *name;
    int is_func;
    int nparams;
    char **params;
    int variadic;           /* last parameter collects the rest */
    Token *body;            /* EOF terminated */
    BuiltinFn *builtin;
};

typedef struct Cond Cond;
struct Cond {
    Cond *next;
    enum { IN_THEN, IN_ELIF, IN_ELSE } ctx;
    int included;
    Token *tok;
};

static HashMap macros;
static Cond *cond_stack;
static Vec quote_dirs, include_dirs;    /* malloc'ed strings */
static HashMap pragma_once;             /* file path -> 1 */
static HashMap include_guards;          /* file path -> guard macro name */
static int include_depth;
static int counter;
Vec pp_deps;

/* ---- hide sets ------------------------------------------------------------------- */
static Hideset *new_hs(const char *name, int len) {
    Hideset *h = aalloc(sizeof *h);
    h->name = name;
    h->len = len;
    return h;
}

static int hs_contains(Hideset *h, const char *s, int len) {
    for (; h; h = h->next)
        if (h->len == len && !memcmp(h->name, s, len)) return 1;
    return 0;
}

static Hideset *hs_union(Hideset *a, Hideset *b) {
    if (!a) return b;
    if (!b) return a;
    Hideset head = {0}, *cur = &head;
    for (; a; a = a->next)
        if (!hs_contains(b, a->name, a->len)) cur = cur->next = new_hs(a->name, a->len);
    cur->next = b;
    return head.next;
}

static Hideset *hs_intersection(Hideset *a, Hideset *b) {
    Hideset head = {0}, *cur = &head;
    for (; a; a = a->next)
        if (hs_contains(b, a->name, a->len)) cur = cur->next = new_hs(a->name, a->len);
    return head.next;
}

/* Copy a token list (up to EOF), adding hide set hs and the macro-call origin. */
static Token *add_hideset(Token *tok, Hideset *hs, Token *origin) {
    Token head = {0}, *cur = &head;
    for (; tok && tok->kind != TK_EOF; tok = tok->next) {
        Token *t = copy_token(tok);
        t->hs = hs_union(t->hs, hs);
        if (origin && !t->origin) t->origin = origin;
        cur = cur->next = t;
    }
    return head.next;
}

/* Concatenate list a (EOF-terminated or NULL-terminated) in front of b. */
static Token *append(Token *a, Token *b) {
    if (!a || a->kind == TK_EOF) return b;
    Token head = {0}, *cur = &head;
    for (; a && a->kind != TK_EOF; a = a->next) cur = cur->next = copy_token(a);
    cur->next = b;
    return head.next;
}

/* ---- small helpers --------------------------------------------------------------- */
static int is_hash(Token *t) { return t->bol && t->kind == TK_PUNCT && t->len == 1 && t->loc[0] == '#'; }

static Token *skip_line(Token *tok) {
    if (tok->bol || tok->kind == TK_EOF) return tok;
    warn_tok(tok, "extra tokens at end of directive");
    while (!tok->bol && tok->kind != TK_EOF) tok = tok->next;
    return tok;
}

/* Copy the rest of the directive line into a new EOF-terminated list. */
static Token *copy_line(Token **rest, Token *tok) {
    Token head = {0}, *cur = &head;
    for (; !tok->bol; tok = tok->next) cur = cur->next = copy_token(tok);
    cur->next = new_eof(tok);
    *rest = tok;
    return head.next;
}

int pp_asm_mode;

static Macro *find_macro(Token *t) {
    if (t->kind != TK_IDENT && t->kind != TK_KEYWORD) return NULL;
    return hm_get(&macros, t->loc, t->len);
}

static Macro *add_macro(char *name, int is_func, Token *body) {
    Macro *m = aalloc(sizeof *m);
    m->name = name;
    m->is_func = is_func;
    m->body = body;
    hm_put(&macros, name, (int)strlen(name), m);
    return m;
}

static Token *new_str_token(const char *s, Token *ref) {
    StrBuf b = {0};
    sb_putc(&b, '"');
    for (const char *p = s; *p; p++) {
        if (*p == '\\' || *p == '"') sb_putc(&b, '\\');
        sb_putc(&b, *p);
    }
    sb_putc(&b, '"');
    char *text = astrdup(b.p);
    sb_free(&b);
    Token *t = tokenize_string(new_srcfile(ref->file ? ref->file->name : "<built-in>", text), text);
    t->file = ref->file;
    t->line = ref->line;
    t->next = NULL;
    return t;
}

static Token *new_num_token(long v, Token *ref) {
    char *text = aformat("%ld", v);
    Token *t = tokenize_string(new_srcfile("<built-in>", text), text);
    t->file = ref->file;
    t->line = ref->line;
    t->loc = text;
    t->next = NULL;
    return t;
}

/* The text of a token list with white space where the source had it (for # and
 * #include <...>). */
static char *join_tokens(Token *tok, Token *end, int quote) {
    StrBuf b = {0};
    for (Token *t = tok; t && t != end && t->kind != TK_EOF; t = t->next) {
        if (t != tok && t->space) sb_putc(&b, ' ');
        if (quote && (t->kind == TK_STR || t->kind == TK_CHAR)) {
            for (int i = 0; i < t->len; i++) {
                if (t->loc[i] == '\\' || t->loc[i] == '"') sb_putc(&b, '\\');
                sb_putc(&b, t->loc[i]);
            }
        } else {
            sb_add(&b, t->loc, t->len);
        }
    }
    char *s = astrdup(b.p ? b.p : "");
    sb_free(&b);
    return s;
}

static Token *stringize(Token *hash, Token *arg) {
    char *s = join_tokens(arg, NULL, 1);
    char *text = aformat("\"%s\"", s);
    Token *t = tokenize_string(new_srcfile("<scratch>", text), text);
    t->next = NULL;
    t->file = hash->file;
    t->line = hash->line;
    t->origin = hash;
    return t;
}

/* a ## b: the two spellings must form exactly one token */
static Token *paste(Token *a, Token *b) {
    char *text = aformat("%.*s%.*s", a->len, a->loc, b->len, b->loc);
    Token *t = tokenize_string(new_srcfile("<scratch>", text), text);
    if (t->next->kind != TK_EOF) {
        error_tok(a, "pasting \"%.*s\" and \"%.*s\" does not give a valid preprocessing token",
                  a->len, a->loc, b->len, b->loc);
    }
    t->next = NULL;
    t->file = a->file;
    t->line = a->line;
    t->space = a->space;
    t->bol = a->bol;
    t->origin = a->origin ? a->origin : a;
    return t;
}

/* ---- #define ------------------------------------------------------------------------ */
static void read_macro_definition(Token **rest, Token *tok) {
    if (tok->kind != TK_IDENT && tok->kind != TK_KEYWORD) {
        error_tok(tok, "macro names must be identifiers");
        while (!tok->bol) tok = tok->next;
        *rest = tok;
        return;
    }
    char *name = tok_str(tok);
    if (!strcmp(name, "defined")) error_tok(tok, "\"defined\" cannot be used as a macro name");
    Token *nametok = tok;
    tok = tok->next;
    Macro *m;
    if (!tok->bol && !tok->space && tok_eq(tok, "(")) {
        /* function-like */
        Vec params = {0};
        int variadic = 0;
        tok = tok->next;
        while (!tok_eq(tok, ")")) {
            if (tok->bol) {
                error_tok(nametok, "missing ')' in macro parameter list");
                break;
            }
            if (params.len || variadic) {
                if (!tok_eq(tok, ",")) {
                    error_tok(tok, "expected ',' or ')' in macro parameter list");
                    break;
                }
                tok = tok->next;
            }
            if (tok_eq(tok, "...")) {
                variadic = 1;
                vec_push(&params, "__VA_ARGS__");
                tok = tok->next;
                if (!tok_eq(tok, ")")) error_tok(tok, "expected ')' after \"...\"");
                break;
            }
            if (tok->kind != TK_IDENT && tok->kind != TK_KEYWORD) {
                error_tok(tok, "expected parameter name");
                break;
            }
            char *pn = tok_str(tok);
            tok = tok->next;
            if (tok_eq(tok, "...")) {          /* GNU named variadic parameter */
                variadic = 1;
                tok = tok->next;
            }
            vec_push(&params, pn);
            if (variadic) {
                if (!tok_eq(tok, ")")) error_tok(tok, "expected ')' after \"...\"");
                break;
            }
        }
        while (!tok->bol && !tok_eq(tok, ")")) tok = tok->next;
        if (!tok->bol) tok = tok->next;
        Token *body = copy_line(rest, tok);
        m = add_macro(name, 1, body);
        m->nparams = params.len;
        m->params = aalloc(sizeof(char *) * (params.len + 1));
        for (int i = 0; i < params.len; i++) m->params[i] = params.data[i];
        m->variadic = variadic;
        vec_free(&params);
        /* # must be followed by a parameter */
        for (Token *t = body; t->kind != TK_EOF; t = t->next) {
            if (tok_eq(t, "#")) {
                Token *n = t->next;
                int ok = 0;
                for (int i = 0; i < m->nparams; i++)
                    if (n->kind != TK_EOF && tok_eq(n, m->params[i])) ok = 1;
                if (!ok && !(n->kind != TK_EOF && tok_eq(n, "__VA_OPT__")))
                    error_tok(t, "'#' is not followed by a macro parameter");
            }
        }
    } else {
        if (!tok->bol && !tok->space) warn_tok(tok, "missing whitespace after the macro name");
        m = add_macro(name, 0, copy_line(rest, tok));
    }
    Token *b = m->body;
    if (b->kind != TK_EOF && tok_eq(b, "##")) error_tok(b, "'##' cannot appear at either end of a macro expansion");
    for (; b->kind != TK_EOF; b = b->next)
        if (b->next->kind == TK_EOF && tok_eq(b, "##"))
            error_tok(b, "'##' cannot appear at either end of a macro expansion");
}

/* ---- macro calls ------------------------------------------------------------------- */
typedef struct MacroArg MacroArg;
struct MacroArg {
    Token *tok;             /* raw tokens, EOF terminated */
    Token *expanded;        /* lazily computed full expansion */
    int done;
};

static Token *expand_list(Token *tok);

static MacroArg *read_macro_args(Token **rest, Token *tok, Macro *m, Token *name) {
    /* tok is '(' */
    int n = m->nparams;
    MacroArg *args = aalloc(sizeof(MacroArg) * (n + 1));
    tok = tok->next;
    int nargs = 0, first_empty = 0;
    for (;;) {
        Token head = {0}, *cur = &head;
        int depth = 0;
        for (;;) {
            if (tok->kind == TK_EOF) {
                error_tok(name, "unterminated argument list invoking macro \"%s\"", m->name);
                *rest = tok;
                for (int k = 0; k <= n; k++)
                    if (!args[k].tok) args[k].tok = new_eof(tok);
                return args;
            }
            if (depth == 0 && tok_eq(tok, ")")) break;
            if (depth == 0 && tok_eq(tok, ",") && !(m->variadic && nargs == n - 1)) break;
            if (tok_eq(tok, "(")) depth++;
            else if (tok_eq(tok, ")")) depth--;
            if (tok->kind == TK_OTHER && tok->len == 0) {   /* end-of-include marker */
                tok = tok->next;
                continue;
            }
            Token *c = copy_token(tok);
            if (cur == &head) c->space = 0;
            cur = cur->next = c;
            tok = tok->next;
        }
        cur->next = new_eof(tok);
        if (nargs == 0) first_empty = head.next->kind == TK_EOF;
        if (nargs < n) args[nargs].tok = head.next;
        nargs++;
        if (tok_eq(tok, ")")) break;
        tok = tok->next;    /* ',' */
    }
    if (n == 0) {
        if (nargs > 1 || !first_empty)
            error_tok(name, "macro \"%s\" passed %d arguments, but takes just 0", m->name, nargs);
    } else if (nargs < n && !(m->variadic && nargs == n - 1)) {
        error_tok(name, "macro \"%s\" requires %d arguments, but only %d given", m->name, n, nargs);
    } else if (nargs > n) {
        error_tok(name, "macro \"%s\" passed %d arguments, but takes just %d", m->name, nargs, n);
    }
    for (int k = 0; k <= n; k++)
        if (!args[k].tok) args[k].tok = new_eof(tok);
    *rest = tok;    /* the ')' */
    return args;
}

static int find_param(Macro *m, Token *t) {
    if (t->kind != TK_IDENT && t->kind != TK_KEYWORD) return -1;
    for (int i = 0; i < m->nparams; i++)
        if (tok_eq(t, m->params[i])) return i;
    return -1;
}

static Token *arg_expanded(MacroArg *a) {
    if (!a->done) {
        a->expanded = expand_list(a->tok);
        a->done = 1;
    }
    return a->expanded;
}

static int va_args_empty(Macro *m, MacroArg *args) {
    return m->variadic && args[m->nparams - 1].tok->kind == TK_EOF;
}

/* Substitute arguments into the macro body: the replacement list before rescanning. */
static Token *subst(Macro *m, MacroArg *args, Token *call) {
    Token head = {0}, *cur = &head;
    Token *tok = m->body;
    while (tok->kind != TK_EOF) {
        /* __VA_OPT__(x): x when the variable arguments are not empty */
        if (tok_eq(tok, "__VA_OPT__") && m->variadic && tok_eq(tok->next, "(")) {
            Token *t = tok->next->next;
            int depth = 0;
            Token ihead = {0}, *ic = &ihead;
            while (t->kind != TK_EOF && !(depth == 0 && tok_eq(t, ")"))) {
                if (tok_eq(t, "(")) depth++;
                if (tok_eq(t, ")")) depth--;
                ic = ic->next = copy_token(t);
                t = t->next;
            }
            ic->next = new_eof(t);
            if (!va_args_empty(m, args)) {
                Macro tmp = *m;
                tmp.body = ihead.next;
                Token *r = subst(&tmp, args, call);
                for (; r; r = r->next) cur = cur->next = r;
            }
            tok = t->kind == TK_EOF ? t : t->next;
            continue;
        }
        /* # param */
        if (tok_eq(tok, "#")) {
            int i = find_param(m, tok->next);
            if (i >= 0) {
                Token *s = stringize(tok, args[i].tok);
                s->space = tok->space;
                cur = cur->next = s;
                tok = tok->next->next;
                continue;
            }
        }
        /* GNU: , ## __VA_ARGS__ deletes the comma when the arguments are empty */
        if (tok_eq(tok, ",") && tok_eq(tok->next, "##") && m->variadic &&
            find_param(m, tok->next->next) == m->nparams - 1) {
            if (va_args_empty(m, args)) {
                tok = tok->next->next->next;
            } else {
                cur = cur->next = copy_token(tok);
                tok = tok->next->next;      /* the parameter, substituted unexpanded below */
                for (Token *a = args[m->nparams - 1].tok; a->kind != TK_EOF; a = a->next)
                    cur = cur->next = copy_token(a);
                tok = tok->next;
            }
            continue;
        }
        if (tok_eq(tok, "##")) {
            if (cur == &head) {
                tok = tok->next;
                continue;
            }
            Token *rhs = tok->next;
            int i = find_param(m, rhs);
            if (i >= 0) {
                Token *a = args[i].tok;
                if (a->kind != TK_EOF) {
                    /* replace the last token of the result by the pasted one */
                    Token *p = &head;
                    while (p->next != cur) p = p->next;
                    cur = p->next = paste(cur, a);
                    for (a = a->next; a->kind != TK_EOF; a = a->next) cur = cur->next = copy_token(a);
                }
            } else {
                Token *p = &head;
                while (p->next != cur) p = p->next;
                cur = p->next = paste(cur, rhs);
            }
            tok = rhs->next;
            continue;
        }
        int i = find_param(m, tok);
        if (i >= 0) {
            Token *a = args[i].tok;
            if (tok_eq(tok->next, "##")) {
                if (a->kind == TK_EOF) {
                    /* placemarker ## rhs */
                    Token *rhs = tok->next->next;
                    int j = find_param(m, rhs);
                    if (j >= 0) {
                        for (Token *b = args[j].tok; b->kind != TK_EOF; b = b->next) cur = cur->next = copy_token(b);
                    } else if (rhs->kind != TK_EOF) {
                        cur = cur->next = copy_token(rhs);
                    }
                    tok = rhs->kind == TK_EOF ? rhs : rhs->next;
                    continue;
                }
                int first = 1;
                for (; a->kind != TK_EOF; a = a->next) {
                    Token *c = copy_token(a);
                    if (first) c->space = tok->space;
                    first = 0;
                    cur = cur->next = c;
                }
                tok = tok->next;
                continue;
            }
            int first = 1;
            for (Token *e = arg_expanded(&args[i]); e; e = e->next) {
                Token *c = copy_token(e);
                if (first) c->space = tok->space;
                first = 0;
                cur = cur->next = c;
            }
            tok = tok->next;
            continue;
        }
        cur = cur->next = copy_token(tok);
        tok = tok->next;
    }
    (void)call;
    return head.next;
}

/* After an empty expansion the next token inherits the macro name's white space (and
 * line start, for -E output; never for '#', which must not become a directive). */
static Token *keep_flags(Token *next, Token *name) {
    if (next->kind == TK_EOF || (next->kind == TK_OTHER && next->len == 0)) return next;
    Token *n = copy_token(next);
    n->next = next->next;
    if (name->bol && !tok_eq(n, "#")) n->bol = 1;
    if (name->space) n->space = 1;
    return n;
}

/* If tok is a macro to expand, replace it and return 1 with *rest at the first token
 * of the replacement (which is then rescanned together with the rest). */
static int expand_macro(Token **rest, Token *tok) {
    if (tok->noexpand) return 0;
    if (hs_contains(tok->hs, tok->loc, tok->len)) {
        Macro *mm = find_macro(tok);
        if (mm) tok->noexpand = 1;
        return 0;
    }
    Macro *m = find_macro(tok);
    if (!m) return 0;
    if (m->builtin) {
        Token *after = tok->next;
        Token *t = m->builtin(tok, &after);
        if (t) {
            t->bol = tok->bol;
            t->space = tok->space;
            t->next = after;
            *rest = t;
        } else {
            *rest = keep_flags(after, tok);
        }
        return 1;
    }
    if (!m->is_func) {
        Hideset *hs = hs_union(tok->hs, new_hs(m->name, (int)strlen(m->name)));
        Token *body = add_hideset(m->body, hs, tok);
        if (body) {
            body->bol = tok->bol;
            body->space = tok->space;
        }
        *rest = body ? append(body, tok->next) : keep_flags(tok->next, tok);
        return 1;
    }
    /* function-like: only when followed by '(' */
    if (!tok_eq(tok->next, "(")) return 0;
    Token *rparen;
    MacroArg *args = read_macro_args(&rparen, tok->next, m, tok);
    Hideset *hs = hs_intersection(tok->hs, rparen->hs);
    hs = hs_union(hs, new_hs(m->name, (int)strlen(m->name)));
    Token *body = subst(m, args, tok);
    body = add_hideset(body, hs, tok);
    if (body) {
        body->bol = tok->bol;
        body->space = tok->space;
    }
    Token *after = rparen->kind == TK_EOF ? rparen : rparen->next;
    *rest = body ? append(body, after) : keep_flags(after, tok);
    return 1;
}

/* Fully macro-expand an EOF-terminated list (no directives); returns a NULL-terminated
 * list. Used for macro arguments and #if/#include lines. */
static Token *expand_list(Token *tok) {
    Token head = {0}, *cur = &head;
    while (tok->kind != TK_EOF) {
        if (expand_macro(&tok, tok)) continue;
        cur = cur->next = copy_token(tok);
        tok = tok->next;
    }
    cur->next = NULL;
    return head.next;
}

/* ---- #include ---------------------------------------------------------------------- */
static int file_exists(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && !S_ISDIR(st.st_mode);
}

static char *dirname_of(const char *path) {
    const char *s = strrchr(path, '/');
    if (!s) return astrdup(".");
    if (s == path) return astrdup("/");
    return astrndup(path, s - path);
}

static char *search_include(const char *name, int quoted, Token *from) {
    if (name[0] == '/') return file_exists(name) ? astrdup(name) : NULL;
    if (quoted) {
        char *dir = dirname_of(from->file->name);
        char *p = aformat("%s/%s", dir, name);
        if (!strcmp(dir, ".")) p = astrdup(name);
        if (file_exists(p)) return p;
        for (int i = 0; i < quote_dirs.len; i++) {
            p = aformat("%s/%s", (char *)quote_dirs.data[i], name);
            if (file_exists(p)) return p;
        }
    }
    for (int i = 0; i < include_dirs.len; i++) {
        char *p = aformat("%s/%s", (char *)include_dirs.data[i], name);
        if (file_exists(p)) return p;
    }
    return NULL;
}

/* "#ifndef X / #define X ... #endif" covering the whole file: remember X, and skip the
 * file next time if X is still defined (a big speed-up for headers). */
static char *detect_guard(Token *tok) {
    if (!is_hash(tok) || !tok_eq(tok->next, "ifndef")) return NULL;
    tok = tok->next->next;
    if (tok->kind != TK_IDENT) return NULL;
    char *name = tok_str(tok);
    tok = tok->next;
    if (!is_hash(tok) || !tok_eq(tok->next, "define") || !tok_eq(tok->next->next, name)) return NULL;
    int depth = 0;
    while (tok->kind != TK_EOF) {
        if (!is_hash(tok)) {
            tok = tok->next;
            continue;
        }
        Token *d = tok->next;
        if (tok_eq(d, "if") || tok_eq(d, "ifdef") || tok_eq(d, "ifndef")) depth++;
        else if (tok_eq(d, "endif")) {
            if (depth == 0) {
                Token *t = d->next;
                while (t->kind != TK_EOF && !t->bol) t = t->next;
                return t->kind == TK_EOF ? name : NULL;
            }
            depth--;
        }
        tok = d;
    }
    return NULL;
}

static Token *include_file(Token *rest, const char *path, Token *from) {
    if (hm_get(&pragma_once, path, (int)strlen(path))) return rest;
    char *guard = hm_get(&include_guards, path, (int)strlen(path));
    if (guard && hm_get(&macros, guard, (int)strlen(guard))) return rest;
    if (include_depth > 200) {
        error_tok(from, "#include nested too deeply");
        return rest;
    }
    SrcFile *f;
    Token *tok = tokenize_file(path, &f);
    if (!tok) {
        error_tok(from, "cannot open %s", path);
        return rest;
    }
    vec_push(&pp_deps, xstrdup(path));
    char *g = detect_guard(tok);
    if (g) hm_put(&include_guards, astrdup(path), (int)strlen(path), g);
    /* The included file's EOF becomes an "end of include" marker (TK_OTHER, length 0)
     * that preprocess2 removes; it keeps include_depth right. */
    Token *eof = tok;
    while (eof->kind != TK_EOF) eof = eof->next;
    eof->kind = TK_OTHER;
    eof->len = 0;
    eof->loc = "";
    eof->bol = 1;
    eof->next = rest;
    include_depth++;
    return tok;
}

static Token *read_include(Token **rest, Token *tok, char **name_out, int *quoted) {
    Token *start = tok;
    if (tok->bol || tok->kind == TK_EOF) goto bad;
    if (tok->kind == TK_STR && tok->loc[0] == '"') {
        *quoted = 1;
        *name_out = astrndup(tok->loc + 1, tok->len - 2);
        *rest = skip_line(tok->next);
        return start;
    }
    if (tok_eq(tok, "<")) {
        Token *s = tok->next;
        while (!tok_eq(tok, ">")) {
            if (tok->bol || tok->kind == TK_EOF) {
                error_tok(start, "expected '>'");
                *rest = tok;
                return NULL;
            }
            tok = tok->next;
        }
        *quoted = 0;
        *name_out = join_tokens(s, tok, 0);
        *rest = skip_line(tok->next);
        return start;
    }
    if (tok->kind == TK_IDENT) {
        Token *line = copy_line(rest, tok);
        Token *e = expand_list(line);
        if (!e) goto bad;
        Token *end = e;
        while (end->next) end = end->next;
        end->next = new_eof(tok);
        end->next->bol = 1;
        Token *dummy;
        return read_include(&dummy, e, name_out, quoted);
    }
bad:
    error_tok(start, "#include expects \"FILENAME\" or <FILENAME>");
    *rest = tok;
    while (!(*rest)->bol) *rest = (*rest)->next;
    return NULL;
}

/* ---- #if expressions ---------------------------------------------------------------- */
typedef struct {
    int64_t v;
    int u;      /* unsigned */
} PPVal;

typedef struct {
    Token *tok;
    int err;
} PPExpr;

static PPVal pp_cond(PPExpr *e, int eval);

static void pp_err(PPExpr *e, const char *msg) {
    if (!e->err) error_tok(e->tok, "%s in preprocessor expression", msg);
    e->err = 1;
}

static int pp_is(PPExpr *e, const char *s) {
    if (e->tok->kind != TK_EOF && tok_eq(e->tok, s)) {
        e->tok = e->tok->next;
        return 1;
    }
    return 0;
}

static PPVal pp_primary(PPExpr *e, int eval) {
    PPVal r = {0, 0};
    Token *t = e->tok;
    if (pp_is(e, "(")) {
        r = pp_cond(e, eval);
        if (!pp_is(e, ")")) pp_err(e, "missing ')'");
        return r;
    }
    if (t->kind == TK_PPNUM || t->kind == TK_CHAR) {
        Token *c = copy_token(t);
        convert_tokens(c);
        if (c->kind == TK_NUM && c->ty && is_flonum(c->ty)) {
            error_tok(t, "floating constant in preprocessor expression");
            e->err = 1;
        }
        r.v = c->ival;
        r.u = 0;
        if (t->kind == TK_PPNUM) {
            for (int i = 0; i < t->len; i++)
                if (t->loc[i] == 'u' || t->loc[i] == 'U') r.u = 1;
            if (t->loc[0] == '0' && (t->loc[1] == 'x' || t->loc[1] == 'X') && memchr(t->loc, '.', t->len) == NULL &&
                memchr(t->loc, 'p', t->len) == NULL && memchr(t->loc, 'P', t->len) == NULL) {
                /* hex digits e/E are digits, not exponents */
            }
            if ((uint64_t)r.v > INT64_MAX) r.u = 1;
        }
        e->tok = t->next;
        return r;
    }
    if (t->kind == TK_IDENT || t->kind == TK_KEYWORD) {
        /* identifiers left after expansion are 0; "true" too (C, not C++) */
        e->tok = t->next;
        if (tok_eq(e->tok, "(")) {
            error_tok(t, "function-like macro '%.*s' is not defined", t->len, t->loc);
            e->err = 1;
        }
        return r;
    }
    pp_err(e, t->kind == TK_EOF ? "missing expression" : "unexpected token");
    if (t->kind != TK_EOF) e->tok = t->next;
    return r;
}

static PPVal pp_unary(PPExpr *e, int eval) {
    if (pp_is(e, "+")) return pp_unary(e, eval);
    if (pp_is(e, "-")) { PPVal v = pp_unary(e, eval); v.v = (int64_t)(0 - (uint64_t)v.v); return v; }
    if (pp_is(e, "~")) { PPVal v = pp_unary(e, eval); v.v = ~v.v; return v; }
    if (pp_is(e, "!")) { PPVal v = pp_unary(e, eval); v.v = !v.v; v.u = 0; return v; }
    return pp_primary(e, eval);
}

static int pp_prec(Token *t) {
    static const struct { const char *op; int prec; } ops[] = {
        {"*", 10}, {"/", 10}, {"%", 10}, {"+", 9}, {"-", 9}, {"<<", 8}, {">>", 8},
        {"<", 7}, {">", 7}, {"<=", 7}, {">=", 7}, {"==", 6}, {"!=", 6}, {"&", 5},
        {"^", 4}, {"|", 3}, {"&&", 2}, {"||", 1},
    };
    if (t->kind != TK_PUNCT) return 0;
    for (size_t i = 0; i < sizeof ops / sizeof *ops; i++)
        if (tok_eq(t, ops[i].op)) return ops[i].prec;
    return 0;
}

static PPVal pp_binary(PPExpr *e, int minprec, int eval) {
    PPVal l = pp_unary(e, eval);
    for (;;) {
        Token *op = e->tok;
        int prec = pp_prec(op);
        if (!prec || prec < minprec) return l;
        e->tok = op->next;
        if (tok_eq(op, "&&")) {
            PPVal r = pp_binary(e, prec + 1, eval && l.v);
            l.v = l.v && r.v;
            l.u = 0;
            continue;
        }
        if (tok_eq(op, "||")) {
            PPVal r = pp_binary(e, prec + 1, eval && !l.v);
            l.v = l.v || r.v;
            l.u = 0;
            continue;
        }
        PPVal r = pp_binary(e, prec + 1, eval);
        int u = l.u || r.u;
        uint64_t a = (uint64_t)l.v, b = (uint64_t)r.v;
        PPVal res = {0, u};
        if (tok_eq(op, "*")) res.v = (int64_t)(a * b);
        else if (tok_eq(op, "/") || tok_eq(op, "%")) {
            if (b == 0) {
                if (eval) pp_err(e, "division by zero");
                res.v = 0;
            } else if (u) res.v = (int64_t)(tok_eq(op, "/") ? a / b : a % b);
            else if (l.v == INT64_MIN && r.v == -1) res.v = tok_eq(op, "/") ? l.v : 0;
            else res.v = tok_eq(op, "/") ? l.v / r.v : l.v % r.v;
        } else if (tok_eq(op, "+")) res.v = (int64_t)(a + b);
        else if (tok_eq(op, "-")) res.v = (int64_t)(a - b);
        else if (tok_eq(op, "<<")) { res.u = l.u; res.v = b >= 64 ? 0 : (int64_t)(a << b); }
        else if (tok_eq(op, ">>")) {
            res.u = l.u;
            if (b >= 64) res.v = l.u || l.v >= 0 ? 0 : -1;
            else res.v = l.u ? (int64_t)(a >> b) : l.v >> b;
        }
        else if (tok_eq(op, "<")) { res.v = u ? a < b : l.v < r.v; res.u = 0; }
        else if (tok_eq(op, ">")) { res.v = u ? a > b : l.v > r.v; res.u = 0; }
        else if (tok_eq(op, "<=")) { res.v = u ? a <= b : l.v <= r.v; res.u = 0; }
        else if (tok_eq(op, ">=")) { res.v = u ? a >= b : l.v >= r.v; res.u = 0; }
        else if (tok_eq(op, "==")) { res.v = a == b; res.u = 0; }
        else if (tok_eq(op, "!=")) { res.v = a != b; res.u = 0; }
        else if (tok_eq(op, "&")) res.v = (int64_t)(a & b);
        else if (tok_eq(op, "^")) res.v = (int64_t)(a ^ b);
        else if (tok_eq(op, "|")) res.v = (int64_t)(a | b);
        l = res;
    }
}

static PPVal pp_cond(PPExpr *e, int eval) {
    PPVal c = pp_binary(e, 1, eval);
    if (pp_is(e, "?")) {
        PPVal a = pp_cond(e, eval && c.v);
        if (!pp_is(e, ":")) pp_err(e, "expected ':'");
        PPVal b = pp_cond(e, eval && !c.v);
        PPVal r = c.v ? a : b;
        r.u = a.u || b.u;
        return r;
    }
    return c;
}

static PPVal pp_comma(PPExpr *e) {
    PPVal v = pp_cond(e, 1);
    while (pp_is(e, ",")) v = pp_cond(e, 1);
    return v;
}

static Token *has_include_value(Token **rest, Token *tok, Token *kw) {
    /* __has_include("x") / __has_include(<x>) */
    int ok = 0;
    if (!tok_eq(tok, "(")) {
        error_tok(kw, "missing '(' after __has_include");
        *rest = tok;
        return new_num_token(0, kw);
    }
    tok = tok->next;
    char *name = NULL;
    int quoted = 0;
    if (tok->kind == TK_STR) {
        name = astrndup(tok->loc + 1, tok->len - 2);
        quoted = 1;
        tok = tok->next;
    } else if (tok_eq(tok, "<")) {
        Token *s = tok->next;
        while (tok->kind != TK_EOF && !tok_eq(tok, ">")) tok = tok->next;
        name = join_tokens(s, tok, 0);
        if (tok->kind != TK_EOF) tok = tok->next;
    }
    if (name) ok = search_include(name, quoted, kw) != NULL;
    if (tok_eq(tok, ")")) tok = tok->next;
    else error_tok(kw, "missing ')' after __has_include");
    *rest = tok;
    return new_num_token(ok, kw);
}

static int eval_if(Token **rest, Token *hash, Token *tok) {
    Token *line = copy_line(rest, tok);
    /* replace defined X / defined(X) / __has_include before expansion */
    Token head = {0}, *cur = &head;
    for (Token *t = line; t->kind != TK_EOF;) {
        if (tok_eq(t, "defined")) {
            Token *s = t;
            t = t->next;
            int paren = 0;
            if (tok_eq(t, "(")) {
                paren = 1;
                t = t->next;
            }
            if (t->kind != TK_IDENT && t->kind != TK_KEYWORD) {
                error_tok(s, "operator \"defined\" requires an identifier");
                return 0;
            }
            int d = find_macro(t) != NULL;
            t = t->next;
            if (paren) {
                if (!tok_eq(t, ")")) error_tok(s, "missing ')' after \"defined\"");
                else t = t->next;
            }
            cur = cur->next = new_num_token(d, s);
            continue;
        }
        if (tok_eq(t, "__has_include") || tok_eq(t, "__has_include_next")) {
            Token *kw = t;
            cur = cur->next = has_include_value(&t, t->next, kw);
            continue;
        }
        cur = cur->next = copy_token(t);
        t = t->next;
    }
    Token *eof = new_eof(tok);
    cur->next = eof;
    Token *e = expand_list(head.next);
    Token h2 = {0}, *c2 = &h2;
    for (; e; e = e->next) c2 = c2->next = e;
    c2->next = eof;
    if (h2.next == eof) {
        error_tok(hash, "#if with no expression");
        return 0;
    }
    PPExpr ex = {h2.next, 0};
    PPVal v = pp_comma(&ex);
    if (!ex.err && ex.tok->kind != TK_EOF) error_tok(ex.tok, "missing binary operator before token \"%.*s\"", ex.tok->len, ex.tok->loc);
    return v.v != 0;
}

/* ---- conditional skipping -------------------------------------------------------- */
static Cond *push_cond(Token *tok, int included) {
    Cond *c = aalloc(sizeof *c);
    c->next = cond_stack;
    c->ctx = IN_THEN;
    c->tok = tok;
    c->included = included;
    cond_stack = c;
    return c;
}

/* Skip to the matching #elif/#else/#endif (left in place) */
static Token *skip_cond(Token *tok) {
    int depth = 0;
    while (tok->kind != TK_EOF) {
        if (tok->kind == TK_OTHER && tok->len == 0) {
            /* end of an included file inside a skipped group cannot happen: groups are
             * per file, but keep the marker so depth bookkeeping stays right */
            break;
        }
        if (is_hash(tok)) {
            Token *d = tok->next;
            if (tok_eq(d, "if") || tok_eq(d, "ifdef") || tok_eq(d, "ifndef")) {
                depth++;
                tok = d->next;
                continue;
            }
            if (tok_eq(d, "endif")) {
                if (depth == 0) return tok;
                depth--;
                tok = d->next;
                continue;
            }
            if (depth == 0 && (tok_eq(d, "elif") || tok_eq(d, "else"))) return tok;
        }
        tok = tok->next;
    }
    return tok;
}

/* ---- built-in macros ---------------------------------------------------------------- */
static Token *outermost(Token *t) {
    while (t->origin) t = t->origin;
    return t;
}

static Token *file_macro(Token *tok, Token **rest) {
    (void)rest;
    Token *o = outermost(tok);
    return new_str_token(o->file ? o->file->display : "<built-in>", tok);
}
static Token *line_macro(Token *tok, Token **rest) {
    (void)rest;
    Token *o = outermost(tok);
    return new_num_token(o->line + (o->file ? o->file->line_delta : 0), tok);
}
static Token *counter_macro(Token *tok, Token **rest) { (void)rest; return new_num_token(counter++, tok); }
static char *base_file;
static Token *base_file_macro(Token *tok, Token **rest) { (void)rest; return new_str_token(base_file ? base_file : "", tok); }
static Token *include_level_macro(Token *tok, Token **rest) { (void)rest; return new_num_token(include_depth, tok); }

/* _Pragma("...") is dropped (pragmas other than once have no effect here) */
static Token *pragma_op(Token *tok, Token **rest) {
    Token *t = tok->next;
    if (!tok_eq(t, "(") || t->next->kind != TK_STR || !tok_eq(t->next->next, ")")) {
        error_tok(tok, "_Pragma takes a parenthesized string literal");
        return NULL;
    }
    *rest = t->next->next->next;
    return NULL;
}

static void define_builtin(const char *name, BuiltinFn *fn) {
    Macro *m = add_macro((char *)name, 0, NULL);
    m->builtin = fn;
}

/* ---- the directive loop ------------------------------------------------------------- */
static Token *preprocess2(Token *tok) {
    Token head = {0}, *cur = &head;
    while (tok->kind != TK_EOF) {
        if (tok->kind == TK_OTHER && tok->len == 0) {
            /* end of an included file */
            include_depth--;
            tok = tok->next;
            continue;
        }
        if (expand_macro(&tok, tok)) continue;
        if (!is_hash(tok)) {
            cur = cur->next = tok;
            tok = tok->next;
            continue;
        }
        Token *hash = tok;
        tok = tok->next;
        if (tok->bol) continue;         /* null directive */
        if (tok_eq(tok, "include") || tok_eq(tok, "include_next") || tok_eq(tok, "import")) {
            char *name;
            int quoted;
            Token *kw = tok;
            Token *rest;
            if (!read_include(&rest, tok->next, &name, &quoted)) {
                tok = rest;
                continue;
            }
            char *path = search_include(name, quoted, kw);
            if (!path) {
                error_tok(kw->next, "%s: No such file or directory", name);
                tok = rest;
                continue;
            }
            tok = include_file(rest, path, kw);
            continue;
        }
        if (tok_eq(tok, "define")) {
            read_macro_definition(&tok, tok->next);
            continue;
        }
        if (tok_eq(tok, "undef")) {
            tok = tok->next;
            if (tok->kind != TK_IDENT && tok->kind != TK_KEYWORD) error_tok(tok, "macro names must be identifiers");
            else {
                hm_del(&macros, tok->loc, tok->len);
                tok = tok->next;
            }
            tok = skip_line(tok);
            continue;
        }
        if (tok_eq(tok, "if")) {
            int v = eval_if(&tok, hash, tok->next);
            push_cond(hash, v);
            if (!v) tok = skip_cond(tok);
            continue;
        }
        if (tok_eq(tok, "ifdef") || tok_eq(tok, "ifndef")) {
            int neg = tok_eq(tok, "ifndef");
            Token *n = tok->next;
            int d = 0;
            if (n->bol || (n->kind != TK_IDENT && n->kind != TK_KEYWORD)) {
                error_tok(tok, "no macro name given in #%.*s directive", tok->len, tok->loc);
                tok = n;
                while (!tok->bol) tok = tok->next;
            } else {
                d = find_macro(n) != NULL;
                tok = skip_line(n->next);
            }
            int v = neg ? !d : d;
            push_cond(hash, v);
            if (!v) tok = skip_cond(tok);
            continue;
        }
        if (tok_eq(tok, "elif")) {
            if (!cond_stack || cond_stack->ctx == IN_ELSE) {
                error_tok(tok, cond_stack ? "#elif after #else" : "#elif without #if");
                tok = skip_line(tok->next);
                while (!tok->bol) tok = tok->next;
                continue;
            }
            cond_stack->ctx = IN_ELIF;
            if (!cond_stack->included) {
                int v = eval_if(&tok, hash, tok->next);
                if (v) {
                    cond_stack->included = 1;
                    continue;
                }
            } else {
                while (!tok->bol) tok = tok->next;
            }
            tok = skip_cond(tok);
            continue;
        }
        if (tok_eq(tok, "else")) {
            if (!cond_stack || cond_stack->ctx == IN_ELSE) {
                error_tok(tok, cond_stack ? "#else after #else" : "#else without #if");
                tok = skip_line(tok->next);
                continue;
            }
            cond_stack->ctx = IN_ELSE;
            tok = skip_line(tok->next);
            if (cond_stack->included) tok = skip_cond(tok);
            else cond_stack->included = 1;
            continue;
        }
        if (tok_eq(tok, "endif")) {
            if (!cond_stack) error_tok(tok, "#endif without #if");
            else cond_stack = cond_stack->next;
            tok = skip_line(tok->next);
            continue;
        }
        if (tok_eq(tok, "line") || tok->kind == TK_PPNUM) {
            Token *t = tok_eq(tok, "line") ? tok->next : tok;
            Token *rest;
            Token *line = copy_line(&rest, t);
            Token *e = expand_list(line);
            if (!e || e->kind != TK_PPNUM) {
                error_tok(tok, "#line directive requires a positive integer argument");
            } else {
                long n = strtol(astrndup(e->loc, e->len), NULL, 10);
                SrcFile *f = hash->file;
                f->line_delta = (int)(n - (hash->line + 1));
                if (e->next && e->next->kind == TK_STR) {
                    char *s = astrndup(e->next->loc + 1, e->next->len - 2);
                    f->display = s;
                }
            }
            tok = rest;
            continue;
        }
        if (tok_eq(tok, "pragma")) {
            Token *p = tok->next;
            if (tok_eq(p, "once")) {
                char *n = hash->file->name;
                hm_put(&pragma_once, n, (int)strlen(n), (void *)1);
            }
            while (!tok->bol) tok = tok->next;
            continue;
        }
        if (tok_eq(tok, "error") || tok_eq(tok, "warning")) {
            Token *rest;
            Token *line = copy_line(&rest, tok->next);
            char *msg = join_tokens(line, NULL, 0);
            if (tok_eq(tok, "error")) error_tok(hash, "#error %s", msg);
            else warn_tok(hash, "#warning %s", msg);
            tok = rest;
            continue;
        }
        if (tok_eq(tok, "ident") || tok_eq(tok, "sccs") || tok_eq(tok, "assert") || tok_eq(tok, "unassert")) {
            while (!tok->bol) tok = tok->next;
            continue;
        }
        if (!pp_asm_mode) error_tok(tok, "invalid preprocessing directive #%.*s", tok->len, tok->loc);
        while (!tok->bol) tok = tok->next;
    }
    cur->next = tok;
    return head.next;
}

/* ---- setup -------------------------------------------------------------------------- */
static void define_text(const char *name, const char *value) {
    char *text = aformat("%s\n", value);
    Token *body = tokenize_string(new_srcfile("<built-in>", text), text);
    add_macro(astrdup(name), 0, body);
}

void pp_define(const char *spec) {
    const char *eq = strchr(spec, '=');
    if (!eq) {
        define_text(spec, "1");
        return;
    }
    char *name = astrndup(spec, eq - spec);
    char *paren = strchr(name, '(');
    if (paren) {
        /* -D'F(x)=...': run it through #define */
        char *text = aformat("#define %s %s\n", name, eq + 1);
        Token *t = tokenize_string(new_srcfile("<command-line>", text), text);
        preprocess2(t);
        return;
    }
    define_text(name, eq + 1);
}

void pp_undef(const char *name) { hm_del(&macros, name, (int)strlen(name)); }

void pp_add_include(const char *dir, int system) {
    (void)system;
    vec_push(&include_dirs, xstrdup(dir));
}

static const char *predefs[][2] = {
    {"__STDC__", "1"}, {"__STDC_VERSION__", "201112L"}, {"__STDC_HOSTED__", "1"},
    {"__STDC_NO_ATOMICS__", "1"}, {"__STDC_NO_COMPLEX__", "1"}, {"__STDC_NO_THREADS__", "1"},
    {"__STDC_NO_VLA__", "1"}, {"__STDC_UTF_16__", "1"}, {"__STDC_UTF_32__", "1"},
    {"__kern36__", "1"}, {"__kern36", "1"}, {"__kcc__", "1"},
    {"__x86_64__", "1"}, {"__x86_64", "1"}, {"__amd64__", "1"}, {"__amd64", "1"},
    {"__LP64__", "1"}, {"_LP64", "1"}, {"__ELF__", "1"}, {"__unix__", "1"}, {"__unix", "1"},
    {"__CHAR_BIT__", "8"}, {"__SIZEOF_SHORT__", "2"}, {"__SIZEOF_INT__", "4"},
    {"__SIZEOF_LONG__", "8"}, {"__SIZEOF_LONG_LONG__", "8"}, {"__SIZEOF_POINTER__", "8"},
    {"__SIZEOF_FLOAT__", "4"}, {"__SIZEOF_DOUBLE__", "8"}, {"__SIZEOF_LONG_DOUBLE__", "16"},
    {"__SIZEOF_SIZE_T__", "8"}, {"__SIZEOF_WCHAR_T__", "4"}, {"__SIZEOF_PTRDIFF_T__", "8"},
    {"__SIZE_TYPE__", "unsigned long"}, {"__PTRDIFF_TYPE__", "long"}, {"__WCHAR_TYPE__", "int"},
    {"__WINT_TYPE__", "unsigned int"}, {"__INTMAX_TYPE__", "long"},
    {"__UINTMAX_TYPE__", "unsigned long"}, {"__INTPTR_TYPE__", "long"},
    {"__UINTPTR_TYPE__", "unsigned long"}, {"__CHAR16_TYPE__", "unsigned short"},
    {"__CHAR32_TYPE__", "unsigned int"}, {"__INT8_TYPE__", "signed char"},
    {"__INT16_TYPE__", "short"}, {"__INT32_TYPE__", "int"}, {"__INT64_TYPE__", "long"},
    {"__UINT8_TYPE__", "unsigned char"}, {"__UINT16_TYPE__", "unsigned short"},
    {"__UINT32_TYPE__", "unsigned int"}, {"__UINT64_TYPE__", "unsigned long"},
    {"__SCHAR_MAX__", "0x7f"}, {"__SHRT_MAX__", "0x7fff"}, {"__INT_MAX__", "0x7fffffff"},
    {"__LONG_MAX__", "0x7fffffffffffffffL"}, {"__LONG_LONG_MAX__", "0x7fffffffffffffffLL"},
    {"__SIZE_MAX__", "0xffffffffffffffffUL"}, {"__ORDER_LITTLE_ENDIAN__", "1234"},
    {"__ORDER_BIG_ENDIAN__", "4321"}, {"__BYTE_ORDER__", "1234"},
    {"__USER_LABEL_PREFIX__", ""}, {"__REGISTER_PREFIX__", ""}, {"__NO_INLINE__", "1"},
    {"__FLT_EVAL_METHOD__", "0"}, {"__SSE__", "1"}, {"__SSE2__", "1"}, {"__SSE_MATH__", "1"},
    {"__SSE2_MATH__", "1"}, {"__k8", "1"}, {"__k8__", "1"}, {"K36_LIBC", "1"},
};

void pp_init(void) {
    hm_free(&macros);
    hm_free(&pragma_once);
    hm_free(&include_guards);
    cond_stack = NULL;
    include_depth = 0;
    counter = 0;
    for (size_t i = 0; i < sizeof predefs / sizeof *predefs; i++) define_text(predefs[i][0], predefs[i][1]);
    define_builtin("__FILE__", file_macro);
    define_builtin("__LINE__", line_macro);
    define_builtin("__COUNTER__", counter_macro);
    define_builtin("__BASE_FILE__", base_file_macro);
    define_builtin("__INCLUDE_LEVEL__", include_level_macro);
    define_builtin("_Pragma", pragma_op);
    time_t now = time(NULL);
    struct tm *tm = localtime(&now);
    static const char *mon[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    define_text("__DATE__", aformat("\"%s %2d %d\"", mon[tm->tm_mon], tm->tm_mday, tm->tm_year + 1900));
    define_text("__TIME__", aformat("\"%02d:%02d:%02d\"", tm->tm_hour, tm->tm_min, tm->tm_sec));
}

Token *preprocess(Token *tok) {
    if (tok && tok->file) base_file = tok->file->name;
    tok = preprocess2(tok);
    if (cond_stack) error_tok(cond_stack->tok, "unterminated conditional directive");
    cond_stack = NULL;
    return tok;
}

/* -E: print the token list, keeping lines roughly where they were. */
void pp_print(FILE *out, Token *tok) {
    SrcFile *file = NULL;
    int line = 0;
    int first = 1;
    for (Token *t = tok; t && t->kind != TK_EOF; t = t->next) {
        Token *o = outermost(t);
        if (t->bol || first) {
            if (o->file != file || o->line < line || o->line > line + 8) {
                if (!first) fputc('\n', out);
                if (o->file) fprintf(out, "# %d \"%s\"\n", o->line + o->file->line_delta, o->file->display);
                file = o->file;
                line = o->line;
            } else {
                if (!first) fputc('\n', out);
                while (line < o->line) {
                    fputc('\n', out);
                    line++;
                }
            }
            line = o->line;
            if (t->space) fputc(' ', out);
        } else if (t->space) {
            fputc(' ', out);
        }
        first = 0;
        fwrite(t->loc, 1, t->len, out);
    }
    fputc('\n', out);
}
