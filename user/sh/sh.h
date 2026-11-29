/* sh.h - the kern36 shell: shared declarations.
 *
 * How the pieces fit together (one file each):
 *
 *   main.c      start-up, options (-c, -i, -l, -e, -x, -s), reading input, the read-parse-
 *               execute loop, /etc/profile and ~/.profile.
 *   lex.c       the lexer: source text -> tokens (words, operators, here-document bodies).
 *               Words keep their quotes; expansion interprets them later.
 *   parse.c     the parser: tokens -> syntax tree (struct node), recursive descent over the
 *               grammar documented in docs/userland.md.
 *   expand.c    word expansion: ~, $VAR / ${...}, $(...) and `...`, $((...)), field
 *               splitting, pathname expansion (glob.c), quote removal.
 *   arith.c     $((...)) arithmetic.
 *   exec.c      the executor: runs a tree; fork/exec, pipes, redirections, jobs, waiting.
 *   builtins.c  cd, echo, test, read, set, export, ... (commands run inside the shell).
 *   vars.c      shell variables, the environment, positional parameters, functions, aliases.
 *   lineedit.c  the interactive line editor: raw terminal mode, cursor keys, history, Tab.
 *   glob.c      pathname expansion (*, ?, [...]) with sorting.
 */
#ifndef SH_H
#define SH_H
#include <stddef.h>
#include <sys/types.h>

/* ---- dynamic arrays and strings -------------------------------------------------------- */
struct strvec { char **v; int n, cap; };      /* v[n] is always NULL */
void sv_push(struct strvec *sv, char *s);     /* takes ownership of s */
void sv_free(struct strvec *sv);

struct strbuf { char *s; size_t len, cap; };  /* s is always NUL-terminated once used */
void sb_putc(struct strbuf *b, char c);
void sb_puts(struct strbuf *b, const char *s);
void sb_putn(struct strbuf *b, const char *s, size_t n);
char *sb_take(struct strbuf *b);              /* returns s (malloc'ed), resets b */

void *xmalloc(size_t n);
void *xrealloc(void *p, size_t n);
char *xstrdup(const char *s);
char *xstrndup(const char *s, size_t n);

/* ---- syntax tree ------------------------------------------------------------------------- */
enum redir_type {
    R_IN,        /* <    */
    R_OUT,       /* >    */
    R_CLOBBER,   /* >|   */
    R_APPEND,    /* >>   */
    R_RDWR,      /* <>   */
    R_DUPIN,     /* <&   */
    R_DUPOUT,    /* >&   */
    R_BOTH,      /* &>   (stdout and stderr) */
    R_BOTHAPP,   /* &>>  */
    R_HEREDOC,   /* <<, <<- */
};

struct redir {
    int fd;                /* the descriptor being redirected */
    enum redir_type type;
    char *word;            /* target (raw word) or here-document delimiter */
    char *heredoc;         /* here-document body (raw) */
    int heredoc_expand;    /* delimiter was unquoted: expand $, ` and \ in the body */
    int strip_tabs;        /* <<- */
    struct redir *next;
};

enum node_type {
    N_CMD,       /* simple command: assignments, words, redirections */
    N_PIPE,      /* a | b | c        kids[] */
    N_AND,       /* a && b           a, b */
    N_OR,        /* a || b           a, b */
    N_SEQ,       /* a ; b            a, b */
    N_BG,        /* a &              a */
    N_NOT,       /* ! a              a */
    N_SUBSHELL,  /* ( a )            a */
    N_GROUP,     /* { a; }           a */
    N_IF,        /* if a then b else c fi */
    N_WHILE,     /* while a do b done */
    N_UNTIL,     /* until a do b done */
    N_FOR,       /* for name in words do b done */
    N_CASE,      /* case word in pattern) list ;; ... esac */
    N_FUNC,      /* name() body */
};

struct case_item {
    char **patterns;       /* raw words */
    int npatterns;
    struct node *body;     /* may be NULL */
    struct case_item *next;
};

struct node {
    enum node_type type;
    int lineno;
    struct node *a, *b, *c;
    struct node **kids;    /* N_PIPE */
    int nkids;
    char **words;          /* N_CMD argument words; N_FOR word list; raw text */
    int nwords;
    char **assigns;        /* N_CMD prefix assignments "NAME=value" (raw) */
    int nassigns;
    struct redir *redirs;  /* N_CMD and compound commands */
    char *name;            /* N_FOR variable; N_FUNC name; N_CASE word */
    int has_in;            /* N_FOR: an explicit "in" list was given */
    struct case_item *cases;
    char *text;            /* N_BG/N_PIPE: source text for job messages */
};

struct node *node_new(enum node_type t);
void node_free(struct node *n);
struct node *node_copy(const struct node *n);

/* ---- lexer and parser ---------------------------------------------------------------- */
enum parse_result { P_OK, P_EMPTY, P_EOF, P_INCOMPLETE, P_ERROR };

struct parser;
/* A parser reads from a text buffer that can grow (interactive continuation lines). */
struct parser *parser_new(const char *text, const char *source_name, int first_line);
void parser_free(struct parser *p);
void parser_append(struct parser *p, const char *more);
/* Parse one complete command (up to an unquoted newline). On P_OK *out is the tree;
 * P_EMPTY means a blank or comment line was consumed; P_EOF the end of the text;
 * P_INCOMPLETE that the text ended inside a command (more input could complete it);
 * P_ERROR a syntax error, already reported. */
enum parse_result parse_command(struct parser *p, struct node **out);
/* Restart parsing at the beginning of the current (incomplete) command. */
void parser_rewind(struct parser *p);
/* The text of the command just parsed, newlines turned into spaces (for history). */
void parser_command_text(struct parser *p, char *out, size_t cap);
/* Parse a whole string (for eval, -c, $(...)): calls run(tree) for each command. Returns
 * the last status, or 2 on a syntax error. */
int parse_and_run_string(const char *text, const char *name);
/* Find the end of $(...) / `...` / ${...} starting at s (after the opening delimiter).
 * Returns a pointer to the closing character, or NULL if unterminated. */
const char *scan_cmdsub(const char *s);
const char *scan_backquote(const char *s);
const char *scan_brace(const char *s);
const char *scan_arith(const char *s);

/* ---- expansion ---------------------------------------------------------------------------- */
/* Expand a word into fields (split + glob) appended to out. Returns 0 or -1 on error. */
int expand_word(const char *raw, struct strvec *out);
/* Expand to one string without field splitting or globbing (assignments, redirection
 * targets, case words). Returns NULL on error. */
char *expand_str(const char *raw);
/* Expand a case pattern: quoted characters are backslash-escaped for fnmatch. */
char *expand_pattern(const char *raw);
/* Expand $, ` and \ in a here-document body. */
char *expand_heredoc(const char *body);
/* Remove quotes only (here-document delimiters). */
char *unquote(const char *raw);
int is_name(const char *s, size_t len);   /* [A-Za-z_][A-Za-z0-9_]* */
int glob_expand(const char *pattern, struct strvec *out); /* 0 = no match */
int has_glob_chars(const char *pattern);
char *command_subst(const char *cmd);     /* run cmd, return its output (trailing \n removed) */
long arith_eval(const char *expr, int *err);

/* ---- variables ---------------------------------------------------------------------------- */
#define V_EXPORT 1
#define V_READONLY 2
const char *var_get(const char *name);
int var_set(const char *name, const char *value, int flags); /* -1 if readonly */
int var_unset(const char *name);
int var_flags(const char *name);
void var_set_flags(const char *name, int flags);
void var_import_env(char **envp);
char **var_environ(void);                 /* exported variables as NAME=value (cached) */
void var_print(int exported_only);
void var_set_int(const char *name, long v);
/* Local variables of the running function (the "local" builtin). */
void var_push_scope(void);
void var_pop_scope(void);
int var_make_local(const char *name);

/* Positional parameters $1..$n. */
struct posparams { int n; char **v; };
extern struct posparams pos;
void pos_set(int n, char **v);            /* copies */
void pos_free(struct posparams *p);

/* Functions and aliases. */
struct node *func_get(const char *name);
int func_running(const struct node *body);  /* is this body executing now (exec.c)? */
void func_set(const char *name, struct node *body); /* takes ownership */
int func_unset(const char *name);
void func_print(const char *name);
const char *alias_get(const char *name);
void alias_set(const char *name, const char *value);
int alias_unset(const char *name);
void alias_print(const char *name);
void alias_list(void (*fn)(const char *name, void *arg), void *arg);
void func_list(void (*fn)(const char *name, void *arg), void *arg);

/* ---- execution ---------------------------------------------------------------------------- */
#define EX_NOFORK 1    /* we are a child that may simply exec the last command */
#define EX_COND 2      /* inside a condition: "set -e" does not apply */

int exec_node(struct node *n, int flags);
int run_tree(struct node *n);              /* top-level: runs and frees nothing */
_Noreturn void sh_exit(int status);
/* Redirections. With save != NULL the original descriptors are kept so restore_redirs
 * can put them back (for builtins and { } groups run inside the shell). */
struct saved_fd { int fd, copy; };
struct redir_save { struct saved_fd s[16]; int n; };
int apply_redirs(struct redir *r, struct redir_save *save);
void restore_redirs(struct redir_save *save);
int find_command(const char *name, char *out, size_t cap); /* PATH search; 0 if found */

/* Jobs (background pipelines and, interactively, every pipeline). */
void jobs_reap(int report);               /* collect finished background jobs */
int jobs_wait_all(void);
int jobs_wait_pid(pid_t pid);
void jobs_print(void);
int jobs_fg(const char *spec, int bg);
int jobs_count(void);
int job_pid_from_spec(const char *spec);

/* ---- builtins ----------------------------------------------------------------------------- */
typedef int (*builtin_fn)(int argc, char **argv);
struct builtin { const char *name; builtin_fn fn; int special; const char *help; };
const struct builtin *builtin_find(const char *name);
extern const struct builtin builtins[];
int bi_test(int argc, char **argv);
int bi_echo(int argc, char **argv);

/* ---- interactive input --------------------------------------------------------------------- */
int le_init(int fd);                      /* 1 if the line editor can be used on fd */
char *le_readline(const char *prompt);    /* NULL on end of input; "" + le_interrupted on ^C */
extern int le_interrupted;
void hist_add(const char *line);
void hist_load(void);
void hist_print(void);
void hist_clear(void);
void le_restore_terminal(void);
char *prompt_expand(const char *ps);

/* ---- shell state ---------------------------------------------------------------------------- */
struct shell {
    int interactive;
    int login;
    int errexit;           /* set -e */
    int xtrace;            /* set -x */
    int noglob;            /* set -f */
    int nounset;           /* set -u */
    int verbose;           /* set -v */
    int noexec;            /* set -n */
    int monitor;           /* job control: each pipeline in its own process group */
    int status;            /* $? */
    pid_t pid;             /* $$ */
    pid_t last_bg;         /* $! */
    pid_t pgid;            /* the shell's process group */
    int tty_fd;            /* the controlling terminal (-1 if none) */
    int in_subshell;       /* > 0 in forked children */
    int func_depth;
    int loop_depth;
    int breaking;          /* pending "break N" levels */
    int continuing;        /* pending "continue N" levels */
    int returning;         /* pending "return" */
    int cond_depth;        /* > 0 while evaluating a condition (set -e is off) */
    volatile int interrupted; /* SIGINT arrived while the shell itself was running */
    const char *arg0;      /* $0 */
    const char *source;    /* current script name for error messages */
    int lineno;
    int cmdsubs;           /* command substitutions run so far (for an assignment's status) */
    char *exit_trap;       /* trap '...' EXIT */
    char *traps[32];       /* trap '...' SIG */
    volatile int trap_pending[32];
};
extern struct shell sh;

void sh_error(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void run_pending_traps(void);
int source_file(const char *path, int quiet_missing);
#endif
