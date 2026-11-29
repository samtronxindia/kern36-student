/* lex.h - the lexer's interface, shared by lex.c and parse.c only. */
#ifndef SH_LEX_H
#define SH_LEX_H
#include "sh.h"

enum token {
    T_EOF, T_NEWLINE, T_WORD, T_IONUMBER,
    T_SEMI, T_AMP, T_PIPE, T_AND, T_OR, T_LPAREN, T_RPAREN, T_DSEMI,
    T_LESS, T_GREAT, T_DGREAT, T_LESSAND, T_GREATAND, T_LESSGREAT, T_CLOBBER,
    T_DLESS, T_DLESSDASH, T_ANDGREAT, T_ANDDGREAT,
    T_ERROR,
};

#define MAX_ALIAS_SPANS 16

struct parser {
    /* the text being parsed (grows when continuation lines are appended) */
    char *buf;
    size_t len, cap;
    size_t pos;            /* next character to read */
    size_t cmd_start;      /* start of the command being parsed (for parser_rewind) */
    int lineno, cmd_lineno;
    const char *source;    /* script name for messages, or NULL */
    /* the current token (valid after lex_peek) */
    int have_tok;
    enum token tok;
    char *text;            /* T_WORD / T_IONUMBER text */
    size_t tok_start, tok_end;
    int tok_line;
    /* here-documents waiting for their bodies after the next newline */
    struct redir *pending[16];
    int npending;
    /* set when the text ended inside a construct */
    int incomplete;
    int error;             /* a syntax error was reported */
    /* alias expansion bookkeeping: text produced by alias NAME ends at END */
    struct { char *name; size_t end; } spans[MAX_ALIAS_SPANS];
    int nspans;
    int alias_next;        /* the previous alias ended with a blank: check the next word */
};

enum token lex_peek(struct parser *p);
void lex_consume(struct parser *p);
const char *tok_name(enum token t, const char *text);
/* Replace the current word token with an alias's text and re-lex. */
void lex_splice_alias(struct parser *p, const char *name, const char *value);
int lex_in_alias_span(struct parser *p, const char *name);
#endif
