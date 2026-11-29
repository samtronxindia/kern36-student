/* parse.c - the parser: tokens -> syntax tree, by recursive descent.
 *
 * Grammar (a POSIX subset; one C function per rule):
 *
 *   command_line : list (NEWLINE | EOF)
 *   list         : and_or ((';' | '&' | NEWLINE) and_or)* [';' | '&']
 *   and_or       : pipeline (('&&' | '||') newlines pipeline)*
 *   pipeline     : ['!'] command ('|' newlines command)*
 *   command      : simple_command
 *                | compound_command redirection*
 *                | NAME '(' ')' newlines compound_command      (function definition)
 *   compound_command : '(' list ')' | '{' list '}' | if | while | until | for | case
 *   if           : 'if' list 'then' list ('elif' list 'then' list)* ['else' list] 'fi'
 *   while/until  : ('while' | 'until') list 'do' list 'done'
 *   for          : 'for' NAME [newlines 'in' WORD*] (';' | NEWLINE) newlines 'do' list 'done'
 *   case         : 'case' WORD newlines 'in' newlines
 *                    (['('] WORD ('|' WORD)* ')' [list] [';;'] newlines)* 'esac'
 *   simple_command : (ASSIGNMENT | redirection)* WORD (WORD | redirection)*
 *   redirection  : [IO_NUMBER] ('<' | '>' | '>>' | '>|' | '<>' | '<&' | '>&' | '&>' | '&>>'
 *                               | '<<' | '<<-') WORD
 *
 * Inside compound commands newlines separate commands like ';'. Reserved words are only
 * recognised where a command could start. When the text runs out in the middle of a
 * construct the parser reports P_INCOMPLETE, and the caller may append another line and
 * parse the command again from its start (that is how the interactive "> " continuation
 * prompt works). */
#include "lex.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ---- nodes ----------------------------------------------------------------------------- */
struct node *node_new(enum node_type t) {
    struct node *n = calloc(1, sizeof *n);
    if (!n) { fputs("sh: out of memory\n", stderr); _exit(2); }
    n->type = t;
    return n;
}

static void free_words(char **w, int n) {
    for (int i = 0; i < n; i++) free(w[i]);
    free(w);
}

static void redir_free(struct redir *r) {
    while (r) {
        struct redir *next = r->next;
        free(r->word);
        free(r->heredoc);
        free(r);
        r = next;
    }
}

void node_free(struct node *n) {
    if (!n) return;
    node_free(n->a);
    node_free(n->b);
    node_free(n->c);
    for (int i = 0; i < n->nkids; i++) node_free(n->kids[i]);
    free(n->kids);
    free_words(n->words, n->nwords);
    free_words(n->assigns, n->nassigns);
    redir_free(n->redirs);
    free(n->name);
    free(n->text);
    for (struct case_item *c = n->cases; c; ) {
        struct case_item *next = c->next;
        free_words(c->patterns, c->npatterns);
        node_free(c->body);
        free(c);
        c = next;
    }
    free(n);
}

static char **copy_words(char **w, int n) {
    if (!w) return 0;
    char **c = xmalloc(sizeof *c * (size_t)(n + 1));
    for (int i = 0; i < n; i++) c[i] = xstrdup(w[i]);
    c[n] = 0;
    return c;
}

static struct redir *redir_copy(const struct redir *r) {
    struct redir *head = 0, **tail = &head;
    for (; r; r = r->next) {
        struct redir *c = xmalloc(sizeof *c);
        *c = *r;
        c->word = r->word ? xstrdup(r->word) : 0;
        c->heredoc = r->heredoc ? xstrdup(r->heredoc) : 0;
        c->next = 0;
        *tail = c;
        tail = &c->next;
    }
    return head;
}

/* Functions outlive the command line that defined them, so their bodies are copied. */
struct node *node_copy(const struct node *n) {
    if (!n) return 0;
    struct node *c = node_new(n->type);
    *c = *n;
    c->a = node_copy(n->a);
    c->b = node_copy(n->b);
    c->c = node_copy(n->c);
    if (n->nkids) {
        c->kids = xmalloc(sizeof *c->kids * (size_t)n->nkids);
        for (int i = 0; i < n->nkids; i++) c->kids[i] = node_copy(n->kids[i]);
    }
    c->words = copy_words(n->words, n->nwords);
    c->assigns = copy_words(n->assigns, n->nassigns);
    c->redirs = redir_copy(n->redirs);
    c->name = n->name ? xstrdup(n->name) : 0;
    c->text = n->text ? xstrdup(n->text) : 0;
    c->cases = 0;
    struct case_item **tail = &c->cases;
    for (const struct case_item *ci = n->cases; ci; ci = ci->next) {
        struct case_item *nc = xmalloc(sizeof *nc);
        nc->patterns = copy_words(ci->patterns, ci->npatterns);
        nc->npatterns = ci->npatterns;
        nc->body = node_copy(ci->body);
        nc->next = 0;
        *tail = nc;
        tail = &nc->next;
    }
    return c;
}

static void push_word(char ***v, int *n, char *w) {
    *v = xrealloc(*v, sizeof **v * (size_t)(*n + 2));
    (*v)[(*n)++] = w;
    (*v)[*n] = 0;
}

/* ---- parser object ----------------------------------------------------------------------- */
struct parser *parser_new(const char *text, const char *source, int first_line) {
    struct parser *p = calloc(1, sizeof *p);
    if (!p) { fputs("sh: out of memory\n", stderr); _exit(2); }
    p->len = strlen(text);
    p->cap = p->len + 1;
    p->buf = xmalloc(p->cap);
    memcpy(p->buf, text, p->len + 1);
    p->source = source;
    p->lineno = p->cmd_lineno = first_line;
    return p;
}

void parser_free(struct parser *p) {
    free(p->buf);
    free(p->text);
    for (int i = 0; i < p->nspans; i++) free(p->spans[i].name);
    free(p);
}

void parser_append(struct parser *p, const char *more) {
    size_t ml = strlen(more);
    if (p->len + ml + 1 > p->cap) {
        p->cap = (p->len + ml + 1) * 2;
        p->buf = xrealloc(p->buf, p->cap);
    }
    memcpy(p->buf + p->len, more, ml + 1);
    p->len += ml;
}

void parser_rewind(struct parser *p) {
    p->pos = p->cmd_start;
    p->lineno = p->cmd_lineno;
    p->have_tok = 0;
    p->incomplete = 0;
    p->error = 0;
    p->npending = 0;
}

void parser_command_text(struct parser *p, char *out, size_t cap) {
    size_t n = p->pos > p->cmd_start ? p->pos - p->cmd_start : 0;
    if (n >= cap) n = cap - 1;
    memcpy(out, p->buf + p->cmd_start, n);
    out[n] = 0;
    while (n && (out[n - 1] == '\n' || out[n - 1] == ' ')) out[--n] = 0;
    for (size_t i = 0; i < n; i++) if (out[i] == '\n') out[i] = ' ';
}

/* ---- errors -------------------------------------------------------------------------------- */
static void syntax_error(struct parser *p, const char *msg) {
    if (p->error || p->incomplete) return;
    p->error = 1;
    if (p->source) fprintf(stderr, "sh: %s: line %d: %s\n", p->source, p->tok_line, msg);
    else fprintf(stderr, "sh: syntax error: %s\n", msg);
}

static void unexpected(struct parser *p) {
    enum token t = lex_peek(p);
    if (t == T_EOF) { p->incomplete = 1; return; }
    char msg[160];
    snprintf(msg, sizeof msg, "syntax error near unexpected token `%.100s'", tok_name(t, p->text));
    syntax_error(p, msg);
}

static int failed(struct parser *p) { return p->error || p->incomplete; }

/* ---- helpers ----------------------------------------------------------------------------- */
static int is_word(struct parser *p, const char *w) {
    return lex_peek(p) == T_WORD && !strcmp(p->text, w);
}

static int accept_word(struct parser *p, const char *w) {
    if (!is_word(p, w)) return 0;
    lex_consume(p);
    return 1;
}

static int expect_word(struct parser *p, const char *w) {
    if (accept_word(p, w)) return 1;
    unexpected(p);
    return 0;
}

static void skip_newlines(struct parser *p) {
    while (lex_peek(p) == T_NEWLINE) lex_consume(p);
}

/* Words that end a list when they appear where a command could start. */
static int is_terminator_word(const char *w) {
    static const char *const t[] = { "then", "else", "elif", "fi", "do", "done", "esac", "}", 0 };
    for (int i = 0; t[i]; i++) if (!strcmp(w, t[i])) return 1;
    return 0;
}

static int is_redir_tok(enum token t) {
    return t == T_LESS || t == T_GREAT || t == T_DGREAT || t == T_LESSAND || t == T_GREATAND ||
           t == T_LESSGREAT || t == T_CLOBBER || t == T_DLESS || t == T_DLESSDASH ||
           t == T_ANDGREAT || t == T_ANDDGREAT || t == T_IONUMBER;
}

static int starts_command(struct parser *p) {
    enum token t = lex_peek(p);
    if (t == T_WORD) return !is_terminator_word(p->text);
    return t == T_LPAREN || is_redir_tok(t);
}

static struct node *parse_list(struct parser *p, int compound);
static struct node *parse_cmd(struct parser *p);

/* ---- redirections ----------------------------------------------------------------------- */
static struct redir *parse_redir(struct parser *p) {
    int fd = -1;
    if (lex_peek(p) == T_IONUMBER) {
        long v = strtol(p->text, 0, 10);
        if (v > 255) { syntax_error(p, "file descriptor out of range"); return 0; }
        fd = (int)v;
        lex_consume(p);
    }
    enum token t = lex_peek(p);
    struct redir *r = calloc(1, sizeof *r);
    if (!r) _exit(2);
    switch (t) {
    case T_LESS: r->type = R_IN; break;
    case T_GREAT: r->type = R_OUT; break;
    case T_CLOBBER: r->type = R_CLOBBER; break;
    case T_DGREAT: r->type = R_APPEND; break;
    case T_LESSGREAT: r->type = R_RDWR; break;
    case T_LESSAND: r->type = R_DUPIN; break;
    case T_GREATAND: r->type = R_DUPOUT; break;
    case T_ANDGREAT: r->type = R_BOTH; break;
    case T_ANDDGREAT: r->type = R_BOTHAPP; break;
    case T_DLESS: case T_DLESSDASH: r->type = R_HEREDOC; r->strip_tabs = t == T_DLESSDASH; break;
    default: free(r); unexpected(p); return 0;
    }
    lex_consume(p);
    if (fd < 0) fd = (r->type == R_IN || r->type == R_RDWR || r->type == R_DUPIN || r->type == R_HEREDOC) ? 0 : 1;
    r->fd = fd;
    if (lex_peek(p) != T_WORD) { free(r); unexpected(p); return 0; }
    r->word = xstrdup(p->text);
    lex_consume(p);
    if (r->type == R_HEREDOC) {
        r->heredoc_expand = !strpbrk(r->word, "'\"\\");
        if (p->npending < 16) p->pending[p->npending++] = r;
        else { syntax_error(p, "too many here-documents on one line"); free(r->word); free(r); return 0; }
    }
    return r;
}

static void add_redir(struct redir **list, struct redir *r) {
    while (*list) list = &(*list)->next;
    *list = r;
}

/* Trailing redirections of a compound command. */
static int parse_redirs(struct parser *p, struct node *n) {
    while (is_redir_tok(lex_peek(p))) {
        struct redir *r = parse_redir(p);
        if (!r) return -1;
        add_redir(&n->redirs, r);
    }
    return 0;
}

/* ---- simple commands ----------------------------------------------------------------------- */
static int is_assignment(const char *w) {
    const char *eq = strchr(w, '=');
    return eq && eq > w && is_name(w, (size_t)(eq - w));
}

/* A word is eligible for alias substitution if it is plain text (no quotes or $). */
static int alias_candidate(const char *w) { return !strpbrk(w, "'\"\\$`=/"); }

static struct node *parse_simple(struct parser *p) {
    struct node *n = node_new(N_CMD);
    n->lineno = p->tok_line;
    for (;;) {
        enum token t = lex_peek(p);
        if (is_redir_tok(t)) {
            struct redir *r = parse_redir(p);
            if (!r) { node_free(n); return 0; }
            add_redir(&n->redirs, r);
            continue;
        }
        if (t != T_WORD) break;
        if (n->nwords == 0 && is_assignment(p->text)) {
            push_word(&n->assigns, &n->nassigns, xstrdup(p->text));
            lex_consume(p);
            continue;
        }
        if ((n->nwords == 0 || p->alias_next) && alias_candidate(p->text)) {
            const char *a = alias_get(p->text);
            int was_next = p->alias_next;
            p->alias_next = 0;
            (void)was_next;
            if (a && !lex_in_alias_span(p, p->text)) {
                lex_splice_alias(p, p->text, a);
                continue;   /* re-read the words the alias produced */
            }
        }
        p->alias_next = 0;
        push_word(&n->words, &n->nwords, xstrdup(p->text));
        lex_consume(p);
    }
    if (!n->nwords && !n->nassigns && !n->redirs) {
        node_free(n);
        unexpected(p);
        return 0;
    }
    return n;
}

/* ---- compound commands ---------------------------------------------------------------------- */
/* A list that must not be empty (bodies of if/while/...). */
static struct node *parse_body(struct parser *p) {
    struct node *n = parse_list(p, 1);
    if (!n && !failed(p)) unexpected(p);
    return n;
}

static struct node *parse_if(struct parser *p) {
    struct node *n = node_new(N_IF);
    n->lineno = p->tok_line;
    lex_consume(p); /* "if" or "elif" */
    if (!(n->a = parse_body(p)) || !expect_word(p, "then") || !(n->b = parse_body(p))) goto fail;
    if (is_word(p, "elif")) {
        if (!(n->c = parse_if(p))) goto fail;
        return n; /* the innermost elif consumed "fi" */
    }
    if (accept_word(p, "else") && !(n->c = parse_body(p))) goto fail;
    if (!expect_word(p, "fi")) goto fail;
    return n;
fail:
    node_free(n);
    return 0;
}

static struct node *parse_loop(struct parser *p, enum node_type t) {
    struct node *n = node_new(t);
    n->lineno = p->tok_line;
    lex_consume(p);
    if (!(n->a = parse_body(p)) || !expect_word(p, "do") || !(n->b = parse_body(p)) ||
        !expect_word(p, "done")) {
        node_free(n);
        return 0;
    }
    return n;
}

static struct node *parse_for(struct parser *p) {
    struct node *n = node_new(N_FOR);
    n->lineno = p->tok_line;
    lex_consume(p);
    if (lex_peek(p) != T_WORD || !is_name(p->text, strlen(p->text))) {
        if (lex_peek(p) == T_WORD) syntax_error(p, "for: bad variable name");
        else unexpected(p);
        goto fail;
    }
    n->name = xstrdup(p->text);
    lex_consume(p);
    skip_newlines(p);
    if (accept_word(p, "in")) {
        n->has_in = 1;
        while (lex_peek(p) == T_WORD) {
            push_word(&n->words, &n->nwords, xstrdup(p->text));
            lex_consume(p);
        }
        if (lex_peek(p) != T_SEMI && lex_peek(p) != T_NEWLINE) { unexpected(p); goto fail; }
        lex_consume(p);
    } else if (lex_peek(p) == T_SEMI) {
        lex_consume(p);
    }
    skip_newlines(p);
    if (!expect_word(p, "do") || !(n->b = parse_body(p)) || !expect_word(p, "done")) goto fail;
    return n;
fail:
    node_free(n);
    return 0;
}

static struct node *parse_case(struct parser *p) {
    struct node *n = node_new(N_CASE);
    n->lineno = p->tok_line;
    lex_consume(p);
    if (lex_peek(p) != T_WORD) { unexpected(p); goto fail; }
    n->name = xstrdup(p->text);
    lex_consume(p);
    skip_newlines(p);
    if (!expect_word(p, "in")) goto fail;
    skip_newlines(p);
    struct case_item **tail = &n->cases;
    while (!is_word(p, "esac")) {
        struct case_item *ci = calloc(1, sizeof *ci);
        if (!ci) _exit(2);
        *tail = ci;
        tail = &ci->next;
        if (lex_peek(p) == T_LPAREN) lex_consume(p);
        for (;;) {
            if (lex_peek(p) != T_WORD) { unexpected(p); goto fail; }
            push_word(&ci->patterns, &ci->npatterns, xstrdup(p->text));
            lex_consume(p);
            if (lex_peek(p) != T_PIPE) break;
            lex_consume(p);
        }
        if (lex_peek(p) != T_RPAREN) { unexpected(p); goto fail; }
        lex_consume(p);
        skip_newlines(p);
        if (lex_peek(p) != T_DSEMI && !is_word(p, "esac")) {
            ci->body = parse_list(p, 1);
            if (failed(p)) goto fail;
        }
        if (lex_peek(p) == T_DSEMI) {
            lex_consume(p);
            skip_newlines(p);
        } else if (!is_word(p, "esac")) {
            unexpected(p);
            goto fail;
        }
    }
    lex_consume(p); /* esac */
    return n;
fail:
    node_free(n);
    return 0;
}

static struct node *parse_group(struct parser *p, enum node_type t) {
    struct node *n = node_new(t);
    n->lineno = p->tok_line;
    lex_consume(p);
    n->a = parse_body(p);
    if (!n->a) { node_free(n); return 0; }
    if (t == N_SUBSHELL) {
        if (lex_peek(p) != T_RPAREN) { unexpected(p); node_free(n); return 0; }
        lex_consume(p);
    } else if (!expect_word(p, "}")) {
        node_free(n);
        return 0;
    }
    return n;
}

/* NAME ( ) : look at the raw text after the current word for "()" */
static int at_function_def(struct parser *p) {
    if (lex_peek(p) != T_WORD || !is_name(p->text, strlen(p->text)) || is_terminator_word(p->text)) return 0;
    size_t i = p->tok_end;
    while (i < p->len && (p->buf[i] == ' ' || p->buf[i] == '\t')) i++;
    if (i >= p->len || p->buf[i] != '(') return 0;
    i++;
    while (i < p->len && (p->buf[i] == ' ' || p->buf[i] == '\t')) i++;
    return i < p->len && p->buf[i] == ')';
}

static struct node *parse_funcdef(struct parser *p, int keyword) {
    struct node *n = node_new(N_FUNC);
    n->lineno = p->tok_line;
    if (keyword) {
        lex_consume(p); /* "function" */
        if (lex_peek(p) != T_WORD) { unexpected(p); node_free(n); return 0; }
    }
    n->name = xstrdup(p->text);
    lex_consume(p);
    if (lex_peek(p) == T_LPAREN) {
        lex_consume(p);
        if (lex_peek(p) != T_RPAREN) { unexpected(p); node_free(n); return 0; }
        lex_consume(p);
    }
    skip_newlines(p);
    n->a = parse_cmd(p);
    if (!n->a) { node_free(n); return 0; }
    if (n->a->type == N_CMD) {
        syntax_error(p, "function body must be a compound command such as { ...; }");
        node_free(n);
        return 0;
    }
    return n;
}

static struct node *parse_cmd(struct parser *p) {
    enum token t = lex_peek(p);
    struct node *n = 0;
    if (t == T_LPAREN) n = parse_group(p, N_SUBSHELL);
    else if (t == T_WORD) {
        const char *w = p->text;
        if (!strcmp(w, "{")) n = parse_group(p, N_GROUP);
        else if (!strcmp(w, "if")) n = parse_if(p);
        else if (!strcmp(w, "while")) n = parse_loop(p, N_WHILE);
        else if (!strcmp(w, "until")) n = parse_loop(p, N_UNTIL);
        else if (!strcmp(w, "for")) n = parse_for(p);
        else if (!strcmp(w, "case")) n = parse_case(p);
        else if (!strcmp(w, "function")) return parse_funcdef(p, 1);
        else if (at_function_def(p)) return parse_funcdef(p, 0);
        else return parse_simple(p);
    } else {
        return parse_simple(p);
    }
    if (n && parse_redirs(p, n) < 0) { node_free(n); return 0; }
    return n;
}

static struct node *parse_pipeline(struct parser *p) {
    size_t start = p->tok_start;
    int neg = 0;
    while (is_word(p, "!")) { lex_consume(p); neg = !neg; }
    struct node *first = parse_cmd(p);
    if (!first) return 0;
    struct node *n = first;
    if (lex_peek(p) == T_PIPE) {
        n = node_new(N_PIPE);
        n->lineno = first->lineno;
        n->kids = xmalloc(sizeof *n->kids);
        n->kids[n->nkids++] = first;
        while (lex_peek(p) == T_PIPE) {
            lex_consume(p);
            skip_newlines(p);
            struct node *c = parse_cmd(p);
            if (!c) { node_free(n); return 0; }
            n->kids = xrealloc(n->kids, sizeof *n->kids * (size_t)(n->nkids + 1));
            n->kids[n->nkids++] = c;
        }
        n->text = xstrndup(p->buf + start, p->tok_start > start ? p->tok_start - start : 0);
    }
    if (neg) {
        struct node *x = node_new(N_NOT);
        x->a = n;
        n = x;
    }
    return n;
}

static struct node *parse_and_or(struct parser *p) {
    struct node *left = parse_pipeline(p);
    while (left) {
        enum token t = lex_peek(p);
        if (t != T_AND && t != T_OR) break;
        lex_consume(p);
        skip_newlines(p);
        struct node *right = parse_pipeline(p);
        if (!right) { node_free(left); return 0; }
        struct node *n = node_new(t == T_AND ? N_AND : N_OR);
        n->a = left;
        n->b = right;
        left = n;
    }
    return left;
}

static struct node *seq(struct node *a, struct node *b) {
    if (!a) return b;
    struct node *n = node_new(N_SEQ);
    n->a = a;
    n->b = b;
    return n;
}

/* compound != 0: newlines separate commands and the list ends at a terminator word,
 * ')' or ';;'. compound == 0: the top-level list ends at a newline. */
static struct node *parse_list(struct parser *p, int compound) {
    struct node *result = 0;
    if (compound) skip_newlines(p);
    while (starts_command(p)) {
        size_t start = p->tok_start;
        struct node *n = parse_and_or(p);
        if (!n) { node_free(result); return 0; }
        enum token t = lex_peek(p);
        if (t == T_AMP) {
            struct node *bg = node_new(N_BG);
            bg->a = n;
            bg->lineno = n->lineno;
            size_t end = p->tok_start;
            while (end > start && (p->buf[end - 1] == ' ' || p->buf[end - 1] == '\t')) end--;
            bg->text = xstrndup(p->buf + start, end - start);
            n = bg;
            lex_consume(p);
        } else if (t == T_SEMI) {
            lex_consume(p);
        } else if (t == T_NEWLINE && compound) {
            lex_consume(p);
        } else {
            result = seq(result, n);
            break;
        }
        result = seq(result, n);
        if (compound) skip_newlines(p);
    }
    if (failed(p)) { node_free(result); return 0; }
    return result;
}

/* ---- entry points ------------------------------------------------------------------------- */
enum parse_result parse_command(struct parser *p, struct node **out) {
    *out = 0;
    p->cmd_start = p->pos;
    p->cmd_lineno = p->lineno;
    p->have_tok = 0;
    p->incomplete = 0;
    p->error = 0;
    p->npending = 0;
    for (int i = 0; i < p->nspans; i++) free(p->spans[i].name);
    p->nspans = 0;
    p->alias_next = 0;
    enum token t = lex_peek(p);
    if (t == T_EOF) return p->incomplete ? P_INCOMPLETE : P_EOF;
    if (t == T_NEWLINE) { lex_consume(p); return P_EMPTY; }
    struct node *n = parse_list(p, 0);
    if (n && !failed(p)) {
        t = lex_peek(p);
        if (t == T_NEWLINE) lex_consume(p);
        else if (t == T_EOF) { if (p->incomplete) { node_free(n); return P_INCOMPLETE; } }
        else { unexpected(p); }
    } else if (!n && !failed(p)) {
        unexpected(p);
    }
    if (p->incomplete) { node_free(n); return P_INCOMPLETE; }
    if (p->error || !n) {
        node_free(n);
        /* skip the rest of the offending line so parsing can resume after it */
        while (p->pos < p->len && p->buf[p->pos] != '\n') p->pos++;
        if (p->pos < p->len) { p->pos++; p->lineno++; }
        p->have_tok = 0;
        return P_ERROR;
    }
    *out = n;
    return P_OK;
}

/* For eval, sh -c, sourced files read whole, and command substitution. */
int parse_and_run_string(const char *text, const char *name) {
    struct parser *p = parser_new(text, name, 1);
    int status = 0;
    for (;;) {
        struct node *n;
        enum parse_result r = parse_command(p, &n);
        if (r == P_EOF) break;
        if (r == P_EMPTY) continue;
        if (r == P_INCOMPLETE) {
            if (name) fprintf(stderr, "sh: %s: line %d: syntax error: unexpected end of file\n", name, p->lineno);
            else fprintf(stderr, "sh: syntax error: unexpected end of file\n");
            status = 2;
            break;
        }
        if (r == P_ERROR) {
            status = 2;
            if (!sh.interactive) break; /* a script stops at a syntax error */
            continue;
        }
        sh.lineno = n->lineno;
        status = run_tree(n);
        node_free(n);
        if (sh.breaking || sh.continuing || sh.returning) break;
    }
    parser_free(p);
    return status;
}
