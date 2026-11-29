/* cc.h - shared declarations for the kern36 C compiler toolchain (cc, as, ld, ar, nm).
 *
 * The compiler is a classic multi-pass design, written from scratch for kern36:
 *
 *   source --lex.c--> tokens --pp.c--> preprocessed tokens --parse.c--> typed AST
 *          --gen.c--> AT&T assembly text --as.c--> ELF64 relocatable object
 *          --ld.c--> static ELF64 executable
 *
 * See docs/compiler.md for a walk-through. Everything allocated while compiling one
 * translation unit comes from an arena (util.c) that is released afterwards. */
#ifndef KCC_CC_H
#define KCC_CC_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdarg.h>

typedef struct Type Type;
typedef struct Member Member;
typedef struct Node Node;
typedef struct Obj Obj;
typedef struct Token Token;
typedef struct SrcFile SrcFile;
typedef struct Hideset Hideset;

/* ---- util.c ------------------------------------------------------------------------ */
void *xmalloc(size_t n);
void *xcalloc(size_t n, size_t m);
void *xrealloc(void *p, size_t n);
char *xstrdup(const char *s);
void *aalloc(size_t n);                 /* zeroed memory from the compilation arena */
char *astrndup(const char *s, size_t n);
char *astrdup(const char *s);
char *aformat(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void arena_release(void);
size_t arena_bytes(void);
void fatal(const char *fmt, ...) __attribute__((format(printf, 1, 2), noreturn));
extern const char *progname;

typedef struct {
    char *p;
    size_t len, cap;
} StrBuf;
void sb_putc(StrBuf *b, int c);
void sb_add(StrBuf *b, const void *p, size_t n);
void sb_puts(StrBuf *b, const char *s);
void sb_printf(StrBuf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void sb_free(StrBuf *b);

typedef struct {
    void **data;
    int len, cap;
} Vec;
void vec_push(Vec *v, void *p);         /* uses malloc: free with vec_free */
void vec_free(Vec *v);

/* String -> pointer hash table (keys are not copied). */
typedef struct {
    struct HashEnt *ents;
    int cap, used, live;
} HashMap;
void *hm_get(HashMap *m, const char *key, int len);
void hm_put(HashMap *m, const char *key, int len, void *val);
void hm_del(HashMap *m, const char *key, int len);
void hm_free(HashMap *m);

char *read_file(const char *path, size_t *len); /* malloc'ed, NUL terminated; NULL on error */
int write_file(const char *path, const void *p, size_t n);
uint64_t align_to(uint64_t n, uint64_t a);

/* ---- diagnostics (util.c) ---------------------------------------------------------- */
struct SrcFile {
    char *name;         /* as written in #include / on the command line */
    char *display;      /* name for messages (#line can change it) */
    char *contents;
    int index;          /* file number */
    int line_delta;     /* #line adjustment */
};
extern int nerrors, nwarnings;
extern int opt_w;       /* -w: no warnings */
extern int opt_wall, opt_wextra;
extern int opt_werror;
extern int max_errors;
void error_tok(Token *tok, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void warn_tok(Token *tok, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void note_tok(Token *tok, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void error_at(SrcFile *f, int line, const char *loc, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
void check_error_limit(void);
/* A syntax error after which parsing cannot continue sensibly: reported, then the
 * parser skips to a recovery point (see parse.c). */
void syntax_error(Token *tok, const char *fmt, ...) __attribute__((format(printf, 2, 3), noreturn));

/* ---- lex.c: tokens ----------------------------------------------------------------- */
typedef enum {
    TK_IDENT, TK_KEYWORD, TK_PUNCT, TK_STR, TK_PPNUM, TK_NUM, TK_CHAR, TK_EOF, TK_OTHER,
} TokenKind;

struct Token {
    TokenKind kind;
    Token *next;
    const char *loc;        /* text of the token */
    int len;
    SrcFile *file;
    int line;
    unsigned char bol;      /* first token on its line */
    unsigned char space;    /* preceded by white space */
    unsigned char noexpand; /* never macro-expand (a painted-blue identifier) */
    unsigned char bad;      /* unterminated literal (an error only if it survives #if) */
    Hideset *hs;            /* macros whose expansion produced this token */
    Token *origin;          /* for tokens produced by macro expansion: the macro call */
    /* filled in by convert_tokens(): */
    Type *ty;               /* type of a number/char/string literal */
    int64_t ival;
    double fval;
    char *str;              /* decoded string literal contents (with terminator) */
    int strsize;            /* in bytes, including terminator */
};

Token *tokenize_file(const char *path, SrcFile **out); /* NULL: cannot read */
extern int lex_asm_mode;    /* preprocessing assembly (.S): '$' is not part of names */
Token *tokenize_string(SrcFile *f, char *text);
SrcFile *new_srcfile(const char *name, char *contents);
int tok_eq(Token *t, const char *s);
char *tok_str(Token *t);                    /* arena copy of the token text */
Token *copy_token(Token *t);
Token *new_eof(Token *ref);
void convert_tokens(Token *tok);            /* keywords, numbers, strings */
int is_keyword(Token *t);
SrcFile **all_srcfiles(int *n);

/* ---- pp.c: preprocessor ------------------------------------------------------------ */
void pp_init(void);
extern int pp_asm_mode;     /* .S: unknown "#..." lines are comments, not errors */
void pp_add_include(const char *dir, int system);
void pp_define(const char *spec);           /* -D NAME or NAME=VALUE */
void pp_undef(const char *name);
Token *preprocess(Token *tok);
void pp_print(FILE *out, Token *tok);       /* -E output */
extern Vec pp_deps;                          /* files included (for -M) */

/* ---- types ------------------------------------------------------------------------- */
typedef enum {
    TY_VOID, TY_BOOL, TY_CHAR, TY_SHORT, TY_INT, TY_LONG, TY_LLONG,
    TY_FLOAT, TY_DOUBLE, TY_LDOUBLE, TY_ENUM,
    TY_PTR, TY_ARRAY, TY_FUNC, TY_STRUCT, TY_UNION,
} TypeKind;

struct Type {
    TypeKind kind;
    int size;               /* sizeof; -1: incomplete */
    int align;
    unsigned char is_unsigned;
    unsigned char is_const, is_volatile;
    unsigned char is_flexible;  /* struct with a flexible array member */
    unsigned char is_variadic;
    unsigned char is_oldstyle;  /* function declared with () */
    unsigned char is_complete;
    unsigned char is_packed;    /* struct/union with __attribute__((packed)) */
    Type *origin;           /* for qualified copies: the unqualified type */
    Type *base;             /* pointer/array element, function return type */
    int array_len;          /* -1: [] */
    Token *name;            /* declarator identifier */
    Token *name_pos;
    Token *tag;             /* struct/union/enum tag, for messages */
    Member *members;
    Type *params;           /* function parameter list (linked through next) */
    Type *next;
    Type *enum_base;        /* enum: underlying integer type */
};

struct Member {
    Member *next;
    Type *ty;
    Token *name;            /* NULL for anonymous struct/union members and padding */
    int offset;
    int align;
    int is_bitfield;
    int bit_offset;         /* within the storage unit at `offset` */
    int bit_width;
    int idx;
};

extern Type *ty_void, *ty_bool, *ty_char, *ty_schar, *ty_uchar, *ty_short, *ty_ushort,
    *ty_int, *ty_uint, *ty_long, *ty_ulong, *ty_llong, *ty_ullong, *ty_float, *ty_double,
    *ty_ldouble;

int is_integer(Type *t);
int is_flonum(Type *t);
int is_numeric(Type *t);
int is_scalar(Type *t);
int is_pointer_like(Type *t);   /* pointer or array */
int is_aggregate(Type *t);      /* struct/union/array */
Type *pointer_to(Type *base);
Type *array_of(Type *base, int len);
Type *func_type(Type *ret);
Type *copy_type(Type *t);
Type *unqual(Type *t);
Type *qualified(Type *t, int is_const, int is_volatile);
Type *enum_type(void);
Type *struct_type(void);
int type_compatible(Type *a, Type *b);
int int_rank(Type *t);
Type *integer_promote(Type *t);
Type *common_type(Type *a, Type *b);
char *type_name(Type *t);           /* for diagnostics, e.g. "unsigned int *" */
void add_type(Node *n);

/* ---- AST --------------------------------------------------------------------------- */
typedef enum {
    ND_NULL_EXPR, ND_ADD, ND_SUB, ND_MUL, ND_DIV, ND_MOD, ND_BITAND, ND_BITOR, ND_BITXOR,
    ND_SHL, ND_SHR, ND_EQ, ND_NE, ND_LT, ND_LE, ND_ASSIGN, ND_COND, ND_COMMA, ND_MEMBER,
    ND_ADDR, ND_DEREF, ND_NOT, ND_BITNOT, ND_LOGAND, ND_LOGOR, ND_NEG,
    ND_RETURN, ND_IF, ND_FOR, ND_DO, ND_SWITCH, ND_CASE, ND_BLOCK, ND_GOTO, ND_GOTO_EXPR,
    ND_LABEL, ND_LABEL_VAL, ND_FUNCALL, ND_EXPR_STMT, ND_STMT_EXPR, ND_VAR, ND_NUM,
    ND_CAST, ND_MEMZERO, ND_VA_START, ND_VA_ARG, ND_VA_COPY, ND_BREAK, ND_CONTINUE,
    ND_BUILTIN,
} NodeKind;

enum { BI_ISNAN, BI_ISINF, BI_ISFINITE, BI_SIGNBIT, BI_TRAP, BI_ALLOCA, BI_BSWAP16, BI_BSWAP32, BI_BSWAP64,
       BI_CLZ, BI_CLZL, BI_CTZ, BI_CTZL, BI_POPCOUNT };

struct Node {
    NodeKind kind;
    Node *next;
    Type *ty;
    Token *tok;
    Node *lhs, *rhs;
    Node *cond, *then, *els, *init, *inc;
    Node *body;             /* block / statement expression */
    Member *member;
    Obj *var;
    Node *args;             /* function call */
    Type *func_ty;
    Obj *ret_buf;           /* struct returned in memory or registers: caller's temporary */
    int64_t val;
    double fval;
    int builtin;
    /* labels */
    char *label;            /* goto/label: user name; case: asm label */
    char *unique_label;
    char *brk_label, *cont_label;
    Node *goto_next;
    /* switch */
    Node *case_next;
    Node *default_case;
    int64_t case_lo, case_hi;
};

typedef struct Reloc Reloc;
struct Reloc {              /* an address in a static initializer */
    Reloc *next;
    int offset;
    char *label;
    int64_t addend;
};

struct Obj {
    Obj *next;
    char *name;             /* C name */
    char *asm_name;         /* label in assembly */
    Type *ty;
    Token *tok;
    int is_local;
    int offset;             /* locals: from %rbp */
    int align;
    int is_function;
    int is_definition;
    int is_static;
    int is_extern;
    int is_tentative;
    int is_inline;
    int is_used;
    int is_param;
    int is_referenced;      /* emitted reference (for static functions) */
    int is_live;            /* static function/object reachable from an emitted one */
    /* global variables */
    char *init_data;
    Reloc *rel;
    int is_string_lit;
    /* functions */
    Obj **params;           /* in declaration order */
    int nparams;
    Node *body;
    Obj *locals;
    Obj *va_area;
    Obj *ret_ptr;           /* hidden pointer for structs returned in memory */
    int stack_size;
};

/* ---- parse.c ----------------------------------------------------------------------- */
Obj *parse(Token *tok);
int64_t const_expr_value(Node *n, int *ok);
Node *new_cast(Node *expr, Type *ty);
extern int opt_fcommon;

/* ---- gen.c ------------------------------------------------------------------------- */
void codegen(Obj *prog, StrBuf *out, const char *srcname);
typedef enum { ARG_INT, ARG_SSE, ARG_MEM } ArgClass;
void classify_struct(Type *t, ArgClass cls[2]); /* per eightbyte; MEM if > 16 bytes */

/* ---- dump.c: --dump-tokens, --dump-ast ---- */
void dump_tokens(FILE *out, Token *tok);
void dump_ast(FILE *out, Obj *prog);

/* ---- as.c -------------------------------------------------------------------------- */
/* Assemble `src` (NUL terminated) into an ELF64 relocatable object in `out`.
 * Returns the number of errors. */
int assemble(const char *src, size_t len, const char *srcname, StrBuf *out);

/* ---- ld.c -------------------------------------------------------------------------- */
typedef struct {
    Vec inputs;             /* file names: .o, .a; "-lNAME" entries resolved by caller */
    const char *output;
    const char *entry;
    uint64_t text_base;
    int gc_sections;
    int verbose;
    int print_map;           /* -s: write no symbol table */
} LinkOptions;
int link_files(LinkOptions *opt);

/* ---- ar.c -------------------------------------------------------------------------- */
int ar_main(int argc, char **argv);
int nm_main(int argc, char **argv);
int size_main(int argc, char **argv);
int as_main(int argc, char **argv);
int ld_main(int argc, char **argv);

#endif
