/* lex.c - the lexer: turns shell source text into tokens.
 *
 * Tokens are operators (; & | && || ( ) ;; < > >> <& >& <> >| << <<- &> &>>), newlines,
 * IO numbers (the 2 in 2>file) and words. A word is returned as its RAW text, quotes
 * and all: deciding what "$x" or '*' means is the job of expansion (expand.c), which runs
 * just before a command executes. The lexer only has to find where a word ends, which
 * means skipping over quoted text, $(...), ${...}, $((...)) and `...`, all of which may
 * contain blanks and operator characters.
 *
 * Here-documents: "cat <<EOF" registers a pending here-document; when the lexer reaches
 * the end of that line it reads the following lines up to "EOF" as the body.
 *
 * Reserved words (if, then, while, ...) are ordinary words to the lexer; the parser
 * recognises them by position. */
#include "lex.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <ctype.h>

static int is_meta(int c) { return c == ' ' || c == '\t' || c == '\n' || c == ';' || c == '&' ||
                                   c == '|' || c == '<' || c == '>' || c == '(' || c == ')'; }

/* ---- scanners for nested constructs (also used by expand.c) ---------------------------- */
/* Skip a single-quoted string starting after the opening quote. */
static const char *skip_squote(const char *s) {
    while (*s && *s != '\'') s++;
    return *s ? s : 0;
}

static const char *skip_dquote(const char *s);

/* Skip one "$..." construct at s (s points at '$'); returns the last character of it. */
static const char *skip_dollar(const char *s) {
    if (s[1] == '(' && s[2] == '(') {
        const char *e = scan_arith(s + 3);
        if (e) return e + 1;
        /* "$((" that is really a command substitution starting with a subshell */
        e = scan_cmdsub(s + 2);
        return e;
    }
    if (s[1] == '(') return scan_cmdsub(s + 2);
    if (s[1] == '{') return scan_brace(s + 2);
    return s;
}

static const char *skip_dquote(const char *s) {
    for (; *s && *s != '"'; s++) {
        if (*s == '\\' && s[1]) s++;
        else if (*s == '$') { s = skip_dollar(s); if (!s) return 0; }
        else if (*s == '`') { s = scan_backquote(s + 1); if (!s) return 0; }
    }
    return *s ? s : 0;
}

const char *scan_backquote(const char *s) {
    for (; *s && *s != '`'; s++)
        if (*s == '\\' && s[1]) s++;
    return *s ? s : 0;
}

/* After "$(": find the matching ')'. Parentheses nest; quotes, backslashes, nested
 * $(...), ${...} and `...` are skipped. A "case" pattern's unbalanced ')' inside $(...)
 * needs the optional leading '(' (documented limitation). */
const char *scan_cmdsub(const char *s) {
    int depth = 1;
    for (; *s; s++) {
        switch (*s) {
        case '\\': if (s[1]) s++; break;
        case '\'': s = skip_squote(s + 1); if (!s) return 0; break;
        case '"': s = skip_dquote(s + 1); if (!s) return 0; break;
        case '`': s = scan_backquote(s + 1); if (!s) return 0; break;
        case '$':
            if (s[1] == '{') { s = scan_brace(s + 2); if (!s) return 0; }
            break;
        case '#': {
            /* a comment inside $(...) runs to the end of the line */
            if (s[-1] == ' ' || s[-1] == '\t' || s[-1] == '\n' || s[-1] == '(') {
                while (*s && *s != '\n') s++;
                if (!*s) return 0;
            }
            break;
        }
        case '(': depth++; break;
        case ')': if (--depth == 0) return s; break;
        }
    }
    return 0;
}

/* After "$((": find the "))" that closes it, counting parentheses. */
const char *scan_arith(const char *s) {
    int depth = 0;
    for (; *s; s++) {
        if (*s == '(') depth++;
        else if (*s == ')') {
            if (depth == 0) return s[1] == ')' ? s : 0;
            depth--;
        } else if (*s == '$' && (s[1] == '(' || s[1] == '{')) {
            s = skip_dollar(s);
            if (!s) return 0;
        } else if (*s == '\'' ) { s = skip_squote(s + 1); if (!s) return 0; }
        else if (*s == '"') { s = skip_dquote(s + 1); if (!s) return 0; }
        else if (*s == '`') { s = scan_backquote(s + 1); if (!s) return 0; }
    }
    return 0;
}

/* After "${": find the matching '}'. */
const char *scan_brace(const char *s) {
    int depth = 1;
    for (; *s; s++) {
        switch (*s) {
        case '\\': if (s[1]) s++; break;
        case '\'': s = skip_squote(s + 1); if (!s) return 0; break;
        case '"': s = skip_dquote(s + 1); if (!s) return 0; break;
        case '`': s = scan_backquote(s + 1); if (!s) return 0; break;
        case '$': s = skip_dollar(s); if (!s) return 0; break;
        case '{': depth++; break;
        case '}': if (--depth == 0) return s; break;
        }
    }
    return 0;
}

/* ---- token names for error messages ------------------------------------------------------ */
const char *tok_name(enum token t, const char *text) {
    switch (t) {
    case T_EOF: return "end of file";
    case T_NEWLINE: return "newline";
    case T_WORD: case T_IONUMBER: return text ? text : "word";
    case T_SEMI: return ";";
    case T_AMP: return "&";
    case T_PIPE: return "|";
    case T_AND: return "&&";
    case T_OR: return "||";
    case T_LPAREN: return "(";
    case T_RPAREN: return ")";
    case T_DSEMI: return ";;";
    case T_LESS: return "<";
    case T_GREAT: return ">";
    case T_DGREAT: return ">>";
    case T_LESSAND: return "<&";
    case T_GREATAND: return ">&";
    case T_LESSGREAT: return "<>";
    case T_CLOBBER: return ">|";
    case T_DLESS: return "<<";
    case T_DLESSDASH: return "<<-";
    case T_ANDGREAT: return "&>";
    case T_ANDDGREAT: return "&>>";
    default: return "?";
    }
}

/* ---- here-document bodies ------------------------------------------------------------------- */
/* Called right after a newline: read the bodies of all pending here-documents. Returns 0,
 * or -1 if the text ends before a delimiter (more input is needed). */
static int read_heredocs(struct parser *p) {
    for (int i = 0; i < p->npending; i++) {
        struct redir *r = p->pending[i];
        char *delim = unquote(r->word);
        struct strbuf body = { 0, 0, 0 };
        sb_puts(&body, "");
        int found = 0;
        while (p->pos < p->len) {
            size_t ls = p->pos;
            char *nl = memchr(p->buf + ls, '\n', p->len - ls);
            if (!nl) break;                         /* last line not complete yet */
            size_t le = (size_t)(nl - p->buf);
            p->pos = le + 1;
            p->lineno++;
            const char *line = p->buf + ls;
            size_t ll = le - ls;
            if (r->strip_tabs) while (ll && *line == '\t') { line++; ll--; }
            if (ll == strlen(delim) && !memcmp(line, delim, ll)) { found = 1; break; }
            sb_putn(&body, line, ll);
            sb_putc(&body, '\n');
        }
        if (!found) {
            free(delim);
            free(body.s);
            return -1;
        }
        free(delim);
        r->heredoc = sb_take(&body);
    }
    p->npending = 0;
    return 0;
}

/* ---- the tokenizer ---------------------------------------------------------------------------- */
static enum token set_tok(struct parser *p, enum token t, size_t start) {
    p->tok = t;
    p->tok_start = start;
    p->tok_end = p->pos;
    p->have_tok = 1;
    return t;
}

static enum token read_token(struct parser *p) {
    free(p->text);
    p->text = 0;
    const char *b = p->buf;
    for (;;) {
        while (p->pos < p->len && (b[p->pos] == ' ' || b[p->pos] == '\t')) p->pos++;
        if (p->pos + 1 < p->len && b[p->pos] == '\\' && b[p->pos + 1] == '\n') {
            p->pos += 2;      /* line continuation */
            p->lineno++;
            continue;
        }
        if (p->pos + 1 == p->len && b[p->pos] == '\\') { p->incomplete = 1; return set_tok(p, T_EOF, p->pos); }
        break;
    }
    if (p->pos < p->len && b[p->pos] == '#') {
        while (p->pos < p->len && b[p->pos] != '\n') p->pos++;
    }
    size_t start = p->pos;
    p->tok_line = p->lineno;
    if (p->pos >= p->len) return set_tok(p, T_EOF, start);
    char c = b[p->pos], d = p->pos + 1 < p->len ? b[p->pos + 1] : 0;
    char e = p->pos + 2 < p->len ? b[p->pos + 2] : 0;
    switch (c) {
    case '\n':
        p->pos++;
        p->lineno++;
        if (p->npending && read_heredocs(p) < 0) {
            p->incomplete = 1;
            return set_tok(p, T_EOF, start);
        }
        return set_tok(p, T_NEWLINE, start);
    case ';':
        p->pos += d == ';' ? 2 : 1;
        return set_tok(p, d == ';' ? T_DSEMI : T_SEMI, start);
    case '&':
        if (d == '&') { p->pos += 2; return set_tok(p, T_AND, start); }
        if (d == '>') {
            if (e == '>') { p->pos += 3; return set_tok(p, T_ANDDGREAT, start); }
            p->pos += 2;
            return set_tok(p, T_ANDGREAT, start);
        }
        p->pos++;
        return set_tok(p, T_AMP, start);
    case '|':
        p->pos += d == '|' ? 2 : 1;
        return set_tok(p, d == '|' ? T_OR : T_PIPE, start);
    case '(': p->pos++; return set_tok(p, T_LPAREN, start);
    case ')': p->pos++; return set_tok(p, T_RPAREN, start);
    case '<':
        if (d == '<') {
            if (e == '-') { p->pos += 3; return set_tok(p, T_DLESSDASH, start); }
            p->pos += 2;
            return set_tok(p, T_DLESS, start);
        }
        if (d == '&') { p->pos += 2; return set_tok(p, T_LESSAND, start); }
        if (d == '>') { p->pos += 2; return set_tok(p, T_LESSGREAT, start); }
        p->pos++;
        return set_tok(p, T_LESS, start);
    case '>':
        if (d == '>') { p->pos += 2; return set_tok(p, T_DGREAT, start); }
        if (d == '&') { p->pos += 2; return set_tok(p, T_GREATAND, start); }
        if (d == '|') { p->pos += 2; return set_tok(p, T_CLOBBER, start); }
        p->pos++;
        return set_tok(p, T_GREAT, start);
    }
    /* a word (or an IO number: digits directly followed by < or >) */
    const char *s = b + p->pos;
    const char *end = b + p->len;
    while (s < end && !is_meta((unsigned char)*s)) {
        const char *q = 0;
        switch (*s) {
        case '\\':
            if (s + 1 >= end) { p->incomplete = 1; return set_tok(p, T_EOF, start); }
            s += 2;
            continue;
        case '\'': q = skip_squote(s + 1); break;
        case '"': q = skip_dquote(s + 1); break;
        case '`': q = scan_backquote(s + 1); break;
        case '$':
            if (s + 1 < end && (s[1] == '(' || s[1] == '{')) q = skip_dollar(s);
            else { s++; continue; }
            break;
        default: s++; continue;
        }
        if (!q || q >= end) { p->incomplete = 1; return set_tok(p, T_EOF, start); }
        /* count newlines inside quotes for line numbers */
        for (const char *t = s; t < q; t++) if (*t == '\n') p->lineno++;
        s = q + 1;
    }
    p->pos = (size_t)(s - b);
    p->text = xstrndup(b + start, p->pos - start);
    int digits = 1;
    for (const char *t = p->text; *t; t++) if (!isdigit((unsigned char)*t)) digits = 0;
    if (digits && p->pos < p->len && (b[p->pos] == '<' || b[p->pos] == '>'))
        return set_tok(p, T_IONUMBER, start);
    return set_tok(p, T_WORD, start);
}

enum token lex_peek(struct parser *p) {
    if (!p->have_tok) read_token(p);
    return p->tok;
}

void lex_consume(struct parser *p) {
    if (!p->have_tok) read_token(p);
    p->have_tok = 0;
}

/* ---- alias expansion ------------------------------------------------------------------------- */
int lex_in_alias_span(struct parser *p, const char *name) {
    for (int i = 0; i < p->nspans; i++)
        if (p->tok_start < p->spans[i].end && !strcmp(p->spans[i].name, name)) return 1;
    return 0;
}

void lex_splice_alias(struct parser *p, const char *name, const char *value) {
    size_t vl = strlen(value), wl = p->tok_end - p->tok_start;
    size_t nlen = p->len - wl + vl;
    if (nlen + 1 > p->cap) {
        p->cap = nlen + 64;
        p->buf = xrealloc(p->buf, p->cap);
    }
    memmove(p->buf + p->tok_start + vl, p->buf + p->tok_end, p->len - p->tok_end + 1);
    memcpy(p->buf + p->tok_start, value, vl);
    p->len = nlen;
    long delta = (long)vl - (long)wl;
    for (int i = 0; i < p->nspans; i++)
        if (p->spans[i].end > p->tok_start) p->spans[i].end = (size_t)((long)p->spans[i].end + delta);
    if (p->nspans < MAX_ALIAS_SPANS) {
        p->spans[p->nspans].name = xstrdup(name);
        p->spans[p->nspans].end = p->tok_start + vl;
        p->nspans++;
    }
    p->alias_next = vl > 0 && (value[vl - 1] == ' ' || value[vl - 1] == '\t');
    p->pos = p->tok_start;
    p->have_tok = 0;
}
