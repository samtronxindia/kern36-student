/* expand.c - word expansion, in the order POSIX specifies:
 *
 *   1. tilde expansion           ~  ~/dir  ~user
 *   2. parameter expansion       $x ${x} ${x:-default} ${#x} ${x%.c} $1 $@ $? ...
 *      command substitution      $(cmd) `cmd`
 *      arithmetic expansion      $((1 + 2))
 *   3. field splitting           results of unquoted expansions split at $IFS characters
 *   4. pathname expansion        *.c  ?  [a-z]   (glob.c)
 *   5. quote removal
 *
 * The expansion of a word is built in an "xbuf": the characters plus one flag byte per
 * character saying where it came from:
 *   0          literal unquoted text from the word: may be a glob character, never split
 *   F_QUOTED   inside quotes or backslash-escaped: never split, never a glob character
 *   F_SPLIT    produced by an unquoted expansion: split at IFS characters, may glob
 * and two zero-width markers: F_BREAK (a forced field boundary, used for "$@") and F_EMPTYQ
 * (quotes were here, so even an empty result is a field: "" is one empty argument).
 * Splitting and globbing then only need to look at the flags. */
#include "sh.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <unistd.h>
#include <errno.h>
#include <fnmatch.h>
#include <pwd.h>
#include <signal.h>
#include <sys/wait.h>

#define F_QUOTED 1
#define F_SPLIT 2
#define F_BREAK 4
#define F_EMPTYQ 8
#define F_MARKER (F_BREAK | F_EMPTYQ)

#define CTX_DQ 1       /* inside "..." */
#define CTX_HEREDOC 2  /* here-document body: only $ ` \ are special */
#define CTX_ASSIGN 4   /* NAME=value: ~ is also expanded after ':' */
#define CTX_DQWORD 8   /* the word of ${x:-word} inside "...": its own "..." quotes are removed */

struct xbuf { char *s; unsigned char *f; size_t len, cap; };
static int exp_error;  /* set by ${x?}, set -u, bad substitutions, arithmetic errors */

static void xb_add(struct xbuf *x, char c, unsigned char f) {
    if (x->len + 1 >= x->cap) {
        x->cap = x->cap ? x->cap * 2 : 64;
        x->s = xrealloc(x->s, x->cap);
        x->f = xrealloc(x->f, x->cap);
    }
    x->s[x->len] = c;
    x->f[x->len] = f;
    x->len++;
}

static void xb_addstr(struct xbuf *x, const char *s, unsigned char f) {
    for (; *s; s++) xb_add(x, *s, f);
}

static void xb_free(struct xbuf *x) { free(x->s); free(x->f); memset(x, 0, sizeof *x); }

int is_name(const char *s, size_t len) {
    if (!len || !(isalpha((unsigned char)s[0]) || s[0] == '_')) return 0;
    for (size_t i = 1; i < len; i++)
        if (!(isalnum((unsigned char)s[i]) || s[i] == '_')) return 0;
    return 1;
}

static void expand_into(const char *s, const char *end, struct xbuf *out, int ctx);

/* ---- parameters ------------------------------------------------------------------------- */
static char numbuf[32];

/* The value of a parameter, or NULL if it is unset. Special parameters: ? $ ! # - 0..9 */
static const char *param_value(const char *name, size_t len) {
    if (len == 1) {
        switch (name[0]) {
        case '?': snprintf(numbuf, sizeof numbuf, "%d", sh.status); return numbuf;
        case '$': snprintf(numbuf, sizeof numbuf, "%d", (int)sh.pid); return numbuf;
        case '!':
            if (!sh.last_bg) return 0;
            snprintf(numbuf, sizeof numbuf, "%d", (int)sh.last_bg);
            return numbuf;
        case '#': snprintf(numbuf, sizeof numbuf, "%d", pos.n); return numbuf;
        case '-': {
            char *p = numbuf;
            if (sh.errexit) *p++ = 'e';
            if (sh.noglob) *p++ = 'f';
            if (sh.interactive) *p++ = 'i';
            if (sh.monitor) *p++ = 'm';
            if (sh.noexec) *p++ = 'n';
            if (sh.nounset) *p++ = 'u';
            if (sh.verbose) *p++ = 'v';
            if (sh.xtrace) *p++ = 'x';
            *p = 0;
            return numbuf;
        }
        case '0': return sh.arg0;
        }
    }
    if (isdigit((unsigned char)name[0])) {
        long i = strtol(name, 0, 10);
        return i >= 1 && i <= pos.n ? pos.v[i - 1] : 0;
    }
    char tmp[256];
    if (len >= sizeof tmp) return 0;
    memcpy(tmp, name, len);
    tmp[len] = 0;
    return var_get(tmp);
}

static void add_value(struct xbuf *out, const char *v, int quoted) {
    xb_addstr(out, v, quoted ? F_QUOTED : F_SPLIT);
}

/* "$@" and "$*" (and their unquoted forms). */
static void add_positionals(struct xbuf *out, char which, int quoted) {
    if (which == '*' && quoted) {
        const char *ifs = var_get("IFS");
        char sep = ifs ? ifs[0] : ' ';
        for (int i = 0; i < pos.n; i++) {
            if (i && sep) xb_add(out, sep, F_QUOTED);
            xb_addstr(out, pos.v[i], F_QUOTED);
        }
        return;
    }
    for (int i = 0; i < pos.n; i++) {
        if (i) xb_add(out, 0, F_BREAK);
        if (quoted) xb_add(out, 0, F_EMPTYQ); /* "$@" keeps empty arguments */
        xb_addstr(out, pos.v[i], quoted ? F_QUOTED : F_SPLIT);
    }
}

/* Expand a sub-word to a plain string (used inside ${...} and $((...))). */
static char *expand_sub(const char *s, const char *end, int ctx) {
    struct xbuf x = { 0, 0, 0, 0 };
    expand_into(s, end, &x, ctx & ~CTX_ASSIGN);
    struct strbuf b = { 0, 0, 0 };
    sb_puts(&b, "");
    for (size_t i = 0; i < x.len; i++) {
        if (x.f[i] & F_EMPTYQ) continue;
        sb_putc(&b, x.f[i] & F_BREAK ? ' ' : x.s[i]);
    }
    xb_free(&x);
    return sb_take(&b);
}

/* Expand a sub-word as a pattern: quoted characters are escaped for fnmatch. */
static char *pattern_sub(const char *s, const char *end, int ctx) {
    struct xbuf x = { 0, 0, 0, 0 };
    expand_into(s, end, &x, ctx & ~CTX_ASSIGN);
    struct strbuf b = { 0, 0, 0 };
    sb_puts(&b, "");
    for (size_t i = 0; i < x.len; i++) {
        if (x.f[i] & F_MARKER) continue;
        if ((x.f[i] & F_QUOTED) && strchr("*?[]\\", x.s[i])) sb_putc(&b, '\\');
        sb_putc(&b, x.s[i]);
    }
    xb_free(&x);
    return sb_take(&b);
}

/* ${name#pat} ${name##pat} ${name%pat} ${name%%pat} */
static char *remove_pattern(const char *v, const char *pat, int suffix, int longest) {
    size_t n = strlen(v);
    char *tmp = xmalloc(n + 1);
    char *result = 0;
    if (!suffix) {
        for (size_t k = 0; k <= n; k++) {
            size_t len = longest ? n - k : k;          /* try prefix lengths in order */
            memcpy(tmp, v, len);
            tmp[len] = 0;
            if (fnmatch(pat, tmp, 0) == 0) { result = xstrdup(v + len); break; }
        }
    } else {
        for (size_t k = 0; k <= n; k++) {
            size_t start = longest ? k : n - k;        /* try suffix start positions */
            if (fnmatch(pat, v + start, 0) == 0) { result = xstrndup(v, start); break; }
        }
    }
    free(tmp);
    return result ? result : xstrdup(v);
}

static void param_error(const char *name, size_t len, const char *msg) {
    fprintf(stderr, "sh: %.*s: %s\n", (int)len, name, msg);
    exp_error = 1;
}

/* ${...}: s points after "${", end at the closing '}'. */
static void expand_braced(const char *s, const char *end, struct xbuf *out, int ctx) {
    int quoted = ctx & (CTX_DQ | CTX_HEREDOC);
    int length = 0;
    /* ${#name} is a length; ${#} alone is $#, and ${#-x} / ${#:-x} apply a default to $# */
    if (*s == '#' && end - s > 1 && !strchr(":-=?+", s[1])) {
        length = 1;
        s++;
    }
    const char *name = s;
    if (s < end && (isalpha((unsigned char)*s) || *s == '_')) {
        while (s < end && (isalnum((unsigned char)*s) || *s == '_')) s++;
    } else if (s < end && isdigit((unsigned char)*s)) {
        while (s < end && isdigit((unsigned char)*s)) s++;
    } else if (s < end && strchr("@*#?$!-0", *s)) {
        s++;
    }
    size_t nlen = (size_t)(s - name);
    if (!nlen) {
        fprintf(stderr, "sh: ${%.*s}: bad substitution\n", (int)(end - name), name);
        exp_error = 1;
        return;
    }
    int is_at = nlen == 1 && (*name == '@' || *name == '*');
    if (length) {
        if (s != end) { fprintf(stderr, "sh: bad substitution\n"); exp_error = 1; return; }
        const char *v = is_at ? 0 : param_value(name, nlen);
        if (is_at) snprintf(numbuf, sizeof numbuf, "%d", pos.n);
        else {
            if (!v && sh.nounset) { param_error(name, nlen, "unbound variable"); return; }
            snprintf(numbuf, sizeof numbuf, "%zu", v ? strlen(v) : (size_t)0);
        }
        xb_addstr(out, numbuf, quoted ? F_QUOTED : F_SPLIT);
        return;
    }
    const char *v = is_at ? (pos.n ? "x" : 0) : param_value(name, nlen);
    if (s == end) {                       /* plain ${name} */
        if (is_at) { add_positionals(out, *name, quoted); return; }
        if (!v && sh.nounset) { param_error(name, nlen, "unbound variable"); return; }
        if (v) add_value(out, v, quoted);
        return;
    }
    int colon = 0;
    if (*s == ':') { colon = 1; s++; }
    char op = s < end ? *s++ : 0;
    int is_set = v != 0 && !(colon && !is_at && !*v) && !(colon && is_at && pos.n == 0);
    if (ctx & CTX_DQ) ctx |= CTX_DQWORD;
    switch (op) {
    case '-':
        if (is_set) { if (is_at) add_positionals(out, *name, quoted); else add_value(out, v, quoted); }
        else expand_into(s, end, out, ctx & ~CTX_ASSIGN);
        return;
    case '+':
        if (is_set) expand_into(s, end, out, ctx & ~CTX_ASSIGN);
        return;
    case '=': {
        if (is_set) { add_value(out, v, quoted); return; }
        if (!is_name(name, nlen)) { param_error(name, nlen, "cannot assign in this way"); return; }
        char *w = expand_sub(s, end, ctx);
        char *nm = xstrndup(name, nlen);
        if (var_set(nm, w, 0) < 0) exp_error = 1;
        add_value(out, w, quoted);
        free(nm);
        free(w);
        return;
    }
    case '?': {
        if (is_set) { if (is_at) add_positionals(out, *name, quoted); else add_value(out, v, quoted); return; }
        char *w = expand_sub(s, end, ctx);
        param_error(name, nlen, *w ? w : "parameter null or not set");
        free(w);
        return;
    }
    case '#': case '%': {
        int longest = s < end && *s == op;
        if (longest) s++;
        if (!v) {
            if (sh.nounset) param_error(name, nlen, "unbound variable");
            return;
        }
        char *pat = pattern_sub(s, end, ctx & ~CTX_DQ);
        char *r = remove_pattern(v, pat, op == '%', longest);
        add_value(out, r, quoted);
        free(pat);
        free(r);
        return;
    }
    }
    fprintf(stderr, "sh: ${%.*s}: bad substitution\n", (int)(end - name), name);
    exp_error = 1;
}

/* $... at s (s points at '$'). Returns the last character consumed. */
static const char *expand_dollar(const char *s, const char *end, struct xbuf *out, int ctx) {
    int quoted = ctx & (CTX_DQ | CTX_HEREDOC);
    const char *p = s + 1;
    if (p >= end) { xb_add(out, '$', quoted ? F_QUOTED : 0); return s; }
    if (*p == '(' && p + 1 < end && p[1] == '(') {
        const char *e = scan_arith(p + 2);
        if (e && e + 1 < end) {
            char *expr = expand_sub(p + 2, e, CTX_DQ);
            int err = 0;
            long v = arith_eval(expr, &err);
            free(expr);
            if (err) { exp_error = 1; return e + 1; }
            snprintf(numbuf, sizeof numbuf, "%ld", v);
            xb_addstr(out, numbuf, quoted ? F_QUOTED : F_SPLIT);
            return e + 1;
        }
    }
    if (*p == '(') {
        const char *e = scan_cmdsub(p + 1);
        if (!e || e >= end) { fprintf(stderr, "sh: unterminated $(\n"); exp_error = 1; return end - 1; }
        char *cmd = xstrndup(p + 1, (size_t)(e - p - 1));
        char *res = command_subst(cmd);
        free(cmd);
        add_value(out, res, quoted);
        free(res);
        return e;
    }
    if (*p == '{') {
        const char *e = scan_brace(p + 1);
        if (!e || e >= end) { fprintf(stderr, "sh: unterminated ${\n"); exp_error = 1; return end - 1; }
        expand_braced(p + 1, e, out, ctx);
        return e;
    }
    if (isalpha((unsigned char)*p) || *p == '_') {
        const char *n = p;
        while (p < end && (isalnum((unsigned char)*p) || *p == '_')) p++;
        const char *v = param_value(n, (size_t)(p - n));
        if (!v && sh.nounset) param_error(n, (size_t)(p - n), "unbound variable");
        if (v) add_value(out, v, quoted);
        return p - 1;
    }
    if (isdigit((unsigned char)*p)) {
        const char *v = param_value(p, 1);
        if (!v && sh.nounset) param_error(p, 1, "unbound variable");
        if (v) add_value(out, v, quoted);
        return p;
    }
    if (*p == '@' || *p == '*') {
        add_positionals(out, *p, quoted);
        return p;
    }
    if (strchr("?$!#-", *p)) {
        const char *v = param_value(p, 1);
        if (v) add_value(out, v, quoted);
        return p;
    }
    xb_add(out, '$', quoted ? F_QUOTED : 0);
    return s;
}

/* `...`: inside, backslash only escapes $ ` and \ . */
static const char *expand_backquote(const char *s, const char *end, struct xbuf *out, int ctx) {
    const char *e = scan_backquote(s + 1);
    if (!e || e >= end) { fprintf(stderr, "sh: unterminated `\n"); exp_error = 1; return end - 1; }
    struct strbuf cmd = { 0, 0, 0 };
    sb_puts(&cmd, "");
    for (const char *q = s + 1; q < e; q++) {
        if (*q == '\\' && q + 1 < e && (q[1] == '$' || q[1] == '`' || q[1] == '\\' ||
                                        ((ctx & CTX_DQ) && q[1] == '"'))) q++;
        sb_putc(&cmd, *q);
    }
    char *res = command_subst(cmd.s);
    free(cmd.s);
    add_value(out, res, ctx & (CTX_DQ | CTX_HEREDOC));
    free(res);
    return e;
}

static void expand_tilde(const char **sp, const char *end, struct xbuf *out, int ctx) {
    const char *s = *sp + 1, *e = s;
    while (e < end && *e != '/' && !((ctx & CTX_ASSIGN) && *e == ':')) {
        if (strchr("'\"\\$`", *e)) { xb_add(out, '~', 0); return; } /* quoted user name: literal */
        e++;
    }
    const char *dir = 0;
    size_t n = (size_t)(e - s);
    if (n == 0) {
        dir = var_get("HOME");
        if (!dir) { struct passwd *pw = getpwuid(getuid()); dir = pw ? pw->pw_dir : 0; }
    } else if (n == 1 && *s == '+') {
        dir = var_get("PWD");
    } else if (n == 1 && *s == '-') {
        dir = var_get("OLDPWD");
    } else {
        char user[128];
        if (n < sizeof user) {
            memcpy(user, s, n);
            user[n] = 0;
            struct passwd *pw = getpwnam(user);
            if (pw) dir = pw->pw_dir;
        }
    }
    if (!dir) { xb_add(out, '~', 0); return; }
    xb_addstr(out, dir, F_QUOTED);
    *sp = e - 1;
}

/* Is the double-quoted text [s, e) exactly "$@" or "${@}"? */
static int is_quoted_at(const char *s, const char *e) {
    return (e - s == 2 && !memcmp(s, "$@", 2)) || (e - s == 4 && !memcmp(s, "${@}", 4));
}

/* Find the closing '"' of a double-quoted string starting after the opening quote. */
static const char *dq_end(const char *s, const char *end) {
    for (; s < end && *s != '"'; s++) {
        if (*s == '\\' && s + 1 < end) s++;
        else if (*s == '`') { s = scan_backquote(s + 1); if (!s) return 0; }
        else if (*s == '$' && s + 1 < end && s[1] == '(') {
            const char *e = (s + 2 < end && s[2] == '(') ? scan_arith(s + 3) : 0;
            s = e ? e + 1 : scan_cmdsub(s + 2);
            if (!s) return 0;
        } else if (*s == '$' && s + 1 < end && s[1] == '{') {
            s = scan_brace(s + 2);
            if (!s) return 0;
        }
    }
    return s < end ? s : 0;
}

/* The main loop: expand the raw text [s, end) into out. */
static void expand_into(const char *s, const char *end, struct xbuf *out, int ctx) {
    const char *start = s;
    for (; s < end && !exp_error; s++) {
        char c = *s;
        if (ctx & (CTX_DQ | CTX_HEREDOC)) {
            if (c == '\\' && s + 1 < end) {
                char d = s[1];
                if (d == '\n') { s++; continue; }
                if (d == '$' || d == '`' || d == '\\' || ((ctx & CTX_DQ) && d == '"')) {
                    xb_add(out, d, F_QUOTED);
                    s++;
                    continue;
                }
                xb_add(out, c, F_QUOTED);
                continue;
            }
            if (c == '$') { s = expand_dollar(s, end, out, ctx); continue; }
            if (c == '`') { s = expand_backquote(s, end, out, ctx); continue; }
            if (c == '"' && (ctx & CTX_DQWORD)) continue;   /* "${u:-"a b"}" */
            xb_add(out, c, F_QUOTED);
            continue;
        }
        switch (c) {
        case '\'': {
            const char *e = memchr(s + 1, '\'', (size_t)(end - s - 1));
            if (!e) e = end;
            xb_add(out, 0, F_EMPTYQ);
            for (const char *q = s + 1; q < e; q++) xb_add(out, *q, F_QUOTED);
            s = e < end ? e : end - 1;
            break;
        }
        case '"': {
            const char *e = dq_end(s + 1, end);
            if (!e) e = end;
            size_t mark = out->len;
            xb_add(out, 0, F_EMPTYQ);
            expand_into(s + 1, e, out, ctx | CTX_DQ);
            if (is_quoted_at(s + 1, e) && pos.n == 0) out->len = mark; /* "$@" with no args: no field */
            s = e < end ? e : end - 1;
            break;
        }
        case '\\':
            if (s + 1 < end) {
                if (s[1] != '\n') xb_add(out, s[1], F_QUOTED);
                s++;
            } else {
                xb_add(out, '\\', F_QUOTED);
            }
            break;
        case '$':
            s = expand_dollar(s, end, out, ctx);
            break;
        case '`':
            s = expand_backquote(s, end, out, ctx);
            break;
        case '~':
            if (s == start || ((ctx & CTX_ASSIGN) && (s[-1] == ':' || s[-1] == '='))) expand_tilde(&s, end, out, ctx);
            else xb_add(out, c, 0);
            break;
        default:
            xb_add(out, c, 0);
        }
    }
}

/* ---- field splitting and globbing --------------------------------------------------------- */
static int ifs_char(char c, const char *ifs) { return c && strchr(ifs, c) != 0; }
static int ifs_white(char c) { return c == ' ' || c == '\t' || c == '\n'; }

/* Emit one field: glob it if it has unquoted pattern characters. */
static void emit_field(struct xbuf *x, size_t from, size_t to, struct strvec *out) {
    struct strbuf plain = { 0, 0, 0 }, pat = { 0, 0, 0 };
    sb_puts(&plain, "");
    sb_puts(&pat, "");
    int globby = 0;
    for (size_t i = from; i < to; i++) {
        if (x->f[i] & F_MARKER) continue;
        char c = x->s[i];
        sb_putc(&plain, c);
        if (x->f[i] & F_QUOTED) {
            if (strchr("*?[]\\", c)) sb_putc(&pat, '\\');
        } else if (c == '*' || c == '?' || c == '[') {
            globby = 1;
        } else if (c == '\\') {
            sb_putc(&pat, '\\');
        }
        sb_putc(&pat, c);
    }
    if (globby && !sh.noglob) {
        int before = out->n;
        glob_expand(pat.s, out);
        if (out->n > before) { free(plain.s); free(pat.s); return; }
    }
    free(pat.s);
    sv_push(out, sb_take(&plain));
}

static void split_fields(struct xbuf *x, struct strvec *out) {
    const char *ifs = var_get("IFS");
    if (!ifs) ifs = " \t\n";
    size_t i = 0, start = 0;
    int started = 0;    /* the current field has content or quotes */
    while (i < x->len) {
        unsigned char f = x->f[i];
        if (f & F_BREAK) {
            if (started) emit_field(x, start, i, out);
            started = 0;
            start = ++i;
            continue;
        }
        if (f & F_EMPTYQ) { started = 1; i++; continue; }
        if ((f & F_SPLIT) && ifs_char(x->s[i], ifs)) {
            int white = ifs_white(x->s[i]);
            if (started || !white) emit_field(x, start, i, out);
            started = 0;
            i++;
            /* swallow IFS white space, and with it at most one non-white IFS character */
            int seen_nonwhite = !white;
            while (i < x->len && (x->f[i] & F_SPLIT) && ifs_char(x->s[i], ifs)) {
                if (!ifs_white(x->s[i])) {
                    if (seen_nonwhite) break;
                    seen_nonwhite = 1;
                }
                i++;
            }
            start = i;
            continue;
        }
        started = 1;
        i++;
    }
    if (started) emit_field(x, start, x->len, out);
}

/* ---- public entry points --------------------------------------------------------------------- */
int expand_word(const char *raw, struct strvec *out) {
    struct xbuf x = { 0, 0, 0, 0 };
    exp_error = 0;
    expand_into(raw, raw + strlen(raw), &x, 0);
    if (exp_error) { xb_free(&x); return -1; }
    split_fields(&x, out);
    xb_free(&x);
    return 0;
}

static char *flatten(struct xbuf *x, int pattern) {
    struct strbuf b = { 0, 0, 0 };
    sb_puts(&b, "");
    for (size_t i = 0; i < x->len; i++) {
        if (x->f[i] & F_EMPTYQ) continue;
        if (x->f[i] & F_BREAK) { sb_putc(&b, ' '); continue; }
        if (pattern && (x->f[i] & F_QUOTED) && strchr("*?[]\\", x->s[i])) sb_putc(&b, '\\');
        sb_putc(&b, x->s[i]);
    }
    return sb_take(&b);
}

static char *expand_one(const char *raw, int ctx, int pattern) {
    struct xbuf x = { 0, 0, 0, 0 };
    exp_error = 0;
    expand_into(raw, raw + strlen(raw), &x, ctx);
    if (exp_error) { xb_free(&x); return 0; }
    char *r = flatten(&x, pattern);
    xb_free(&x);
    return r;
}

char *expand_str(const char *raw) { return expand_one(raw, CTX_ASSIGN, 0); }
char *expand_pattern(const char *raw) { return expand_one(raw, 0, 1); }
char *expand_heredoc(const char *body) { return expand_one(body, CTX_HEREDOC, 0); }

char *unquote(const char *raw) {
    struct strbuf b = { 0, 0, 0 };
    sb_puts(&b, "");
    for (const char *s = raw; *s; s++) {
        if (*s == '\'') { while (*++s && *s != '\'') sb_putc(&b, *s); if (!*s) break; }
        else if (*s == '"') {
            while (*++s && *s != '"') {
                if (*s == '\\' && (s[1] == '"' || s[1] == '\\' || s[1] == '$' || s[1] == '`')) s++;
                sb_putc(&b, *s);
            }
            if (!*s) break;
        } else if (*s == '\\' && s[1]) sb_putc(&b, *++s);
        else sb_putc(&b, *s);
    }
    return sb_take(&b);
}

/* ---- command substitution --------------------------------------------------------------------- */
/* Run cmd in a child shell with its standard output on a pipe; collect what it writes.
 * The status of the command becomes $? (a command line consisting only of assignments
 * keeps it as its own status). */
char *command_subst(const char *cmd) {
    int fds[2];
    struct strbuf b = { 0, 0, 0 };
    sb_puts(&b, "");
    if (pipe(fds) < 0) { sh_error("cannot make a pipe: %s", strerror(errno)); exp_error = 1; return sb_take(&b); }
    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) {
        sh_error("fork: %s", strerror(errno));
        close(fds[0]);
        close(fds[1]);
        exp_error = 1;
        return sb_take(&b);
    }
    if (pid == 0) {
        close(fds[0]);
        if (fds[1] != 1) { dup2(fds[1], 1); close(fds[1]); }
        sh.in_subshell++;
        if (sh.interactive) {
            signal(SIGINT, SIG_DFL);
            signal(SIGQUIT, SIG_DFL);
            signal(SIGTSTP, SIG_DFL);
            signal(SIGTTIN, SIG_DFL);
            signal(SIGTTOU, SIG_DFL);
        }
        sh.interactive = 0;
        sh.monitor = 0;
        int st = parse_and_run_string(cmd, sh.source);
        sh_exit(st);
    }
    close(fds[1]);
    char buf[4096];
    for (;;) {
        ssize_t n = read(fds[0], buf, sizeof buf);
        if (n < 0) { if (errno == EINTR) continue; break; }
        if (n == 0) break;
        for (ssize_t i = 0; i < n; i++) if (buf[i]) sb_putc(&b, buf[i]); /* NUL bytes are dropped */
    }
    close(fds[0]);
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    sh.status = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
    sh.cmdsubs++;
    while (b.len && b.s[b.len - 1] == '\n') b.s[--b.len] = 0;
    return sb_take(&b);
}
