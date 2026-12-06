/* parse.c - recursive-descent parser and type checker: tokens -> typed AST.
 *
 * One function per grammar rule (C11 Annex A), e.g.
 *     assign    = conditional (assign-op assign)?
 *     conditional = logor ("?" expr ":" conditional)?
 *     ...
 *     unary     = ("+" | "-" | "*" | "&" | "!" | "~" | "++" | "--") cast | "sizeof" ... | postfix
 *     postfix   = primary ("[" expr "]" | "(" args ")" | "." ident | "->" ident | "++" | "--")*
 * Types are computed while the tree is built: every node gets its C type, and implicit
 * conversions (integer promotions, usual arithmetic conversions, assignment conversions,
 * array/function decay, pointer scaling) appear as explicit ND_CAST nodes, so code
 * generation never has to think about C typing rules.
 *
 * Compound assignment, ++ and -- are rewritten into plain assignments through a
 * temporary pointer (so the operand is evaluated once). Initializers are parsed into a
 * tree that mirrors the object (handles brace elision and designators) and are then
 * turned into assignments (locals) or bytes plus relocations (static storage).
 *
 * Errors: semantic errors are reported and parsing continues; a syntax error unwinds
 * (longjmp) to the enclosing statement or declaration, skips tokens to a likely
 * synchronisation point and continues, so one run reports several errors. */
#include "cc.h"
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>

/* ---- scopes ------------------------------------------------------------------------ */
typedef struct Binding Binding;
struct Binding {
    Binding *shadow;        /* outer binding of the same name */
    Binding *scope_next;    /* next binding made in the same scope */
    const char *name;
    int len;
    int depth;
    enum { B_VAR, B_TYPEDEF, B_ENUMCONST, B_TAG } kind;
    Obj *var;
    Type *ty;
    int64_t val;
};

typedef struct Scope Scope;
struct Scope {
    Scope *up;
    Binding *idents, *tags;
};

static HashMap ident_map, tag_map;
static Scope *scope;
static int scope_depth;

static void enter_scope(void) {
    Scope *s = aalloc(sizeof *s);
    s->up = scope;
    scope = s;
    scope_depth++;
}

static void unbind_list(HashMap *m, Binding *b) {
    for (; b; b = b->scope_next) {
        if (b->shadow) hm_put(m, b->name, b->len, b->shadow);
        else hm_del(m, b->name, b->len);
    }
}

static void leave_scope(void) {
    unbind_list(&ident_map, scope->idents);
    unbind_list(&tag_map, scope->tags);
    scope = scope->up;
    scope_depth--;
}

static Binding *find_ident(Token *t) { return hm_get(&ident_map, t->loc, t->len); }
static Binding *find_tag(Token *t) { return hm_get(&tag_map, t->loc, t->len); }

static Binding *bind(HashMap *m, Binding **list, Token *name, int kind) {
    Binding *b = aalloc(sizeof *b);
    b->name = name->loc;
    b->len = name->len;
    b->depth = scope_depth;
    b->kind = kind;
    b->shadow = hm_get(m, name->loc, name->len);
    b->scope_next = *list;
    *list = b;
    hm_put(m, name->loc, name->len, b);
    return b;
}

static Binding *bind_ident(Token *name, int kind) { return bind(&ident_map, &scope->idents, name, kind); }

/* ---- parser state -------------------------------------------------------------------- */
typedef struct {
    int is_typedef, is_static, is_extern, is_inline, is_register, is_noreturn;
    int align;
    int is_thread_local;
    int packed;
} VarAttr;

static Obj *globals_head, *globals_tail;
static Obj *cur_fn;
static Node *cur_gotos, *cur_labels;
static char *brk_label, *cont_label;
static Node *cur_switch;
static int unique_id;
static jmp_buf *recover_point;
static int expr_depth, stmt_depth;  /* nesting of expressions and of statements */
#define MAX_NEST 1500
static Token *error_token;
static HashMap global_names;    /* name -> Obj for file-scope objects and functions */
int opt_fcommon;

static char *new_unique(const char *prefix) { return aformat(".L%s.%d", prefix, unique_id++); }

void syntax_error(Token *tok, const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    error_tok(tok, "%s", buf);
    error_token = tok;
    if (recover_point) longjmp(*recover_point, 1);
    exit(1);
}

static int equal(Token *t, const char *s) { return tok_eq(t, s); }

static Token *skip(Token *tok, const char *s) {
    if (!equal(tok, s)) {
        if (tok->kind == TK_EOF) syntax_error(tok, "expected '%s' at end of input", s);
        syntax_error(tok, "expected '%s' before '%.*s'", s, tok->len, tok->loc);
    }
    return tok->next;
}

static int consume(Token **rest, Token *tok, const char *s) {
    if (equal(tok, s)) {
        *rest = tok->next;
        return 1;
    }
    *rest = tok;
    return 0;
}

/* ';' at the end of a statement or declaration. When it is missing but the next token
 * starts a new line (or is '}'), report it and carry on as if it were there: the most
 * common mistake should not hide the rest of the file's errors. */
static Token *expect_semi(Token *tok) {
    if (equal(tok, ";")) return tok->next;
    if (tok->bol || equal(tok, "}")) {
        error_tok(tok, "expected ';' before '%.*s'", tok->len, tok->loc);
        return tok;
    }
    if (tok->kind == TK_EOF) syntax_error(tok, "expected ';' at end of input");
    syntax_error(tok, "expected ';' before '%.*s'", tok->len, tok->loc);
}

static char *get_ident(Token *tok) {
    if (tok->kind != TK_IDENT) syntax_error(tok, "expected an identifier");
    return tok_str(tok);
}

/* ---- nodes ----------------------------------------------------------------------------- */
static Node *new_node(NodeKind kind, Token *tok) {
    Node *n = aalloc(sizeof *n);
    n->kind = kind;
    n->tok = tok;
    return n;
}

static Node *new_num(int64_t v, Type *ty, Token *tok) {
    Node *n = new_node(ND_NUM, tok);
    n->val = v;
    n->ty = ty;
    return n;
}


static Node *new_var_node(Obj *var, Token *tok) {
    Node *n = new_node(ND_VAR, tok);
    n->var = var;
    n->ty = var->ty;
    var->is_used = 1;
    return n;
}

static Node *new_unary(NodeKind kind, Node *expr, Type *ty, Token *tok) {
    Node *n = new_node(kind, tok);
    n->lhs = expr;
    n->ty = ty;
    return n;
}

static Node *new_binary(NodeKind kind, Node *l, Node *r, Type *ty, Token *tok) {
    Node *n = new_node(kind, tok);
    n->lhs = l;
    n->rhs = r;
    n->ty = ty;
    return n;
}

static void check_ldouble(Type *ty, Token *tok) {
    if (ty && ty->kind == TY_LDOUBLE) error_tok(tok, "'long double' is not supported by this compiler (use double)");
}

/* Truncate/extend v to the representation of integer type ty. */
static int64_t wrap_int(int64_t v, Type *ty) {
    if (ty->kind == TY_ENUM) ty = ty->enum_base;
    if (ty->kind == TY_BOOL) return v != 0;
    switch (ty->size) {
    case 1: return ty->is_unsigned ? (int64_t)(uint8_t)v : (int64_t)(int8_t)v;
    case 2: return ty->is_unsigned ? (int64_t)(uint16_t)v : (int64_t)(int16_t)v;
    case 4: return ty->is_unsigned ? (int64_t)(uint32_t)v : (int64_t)(int32_t)v;
    default: return v;
    }
}

Node *new_cast(Node *expr, Type *ty) {
    if (expr->ty == ty) return expr;
    /* the same arithmetic type (e.g. a parameter's copy of int): nothing to convert */
    if (expr->ty && ((is_integer(expr->ty) && is_integer(ty) && expr->ty->kind == ty->kind && ty->kind != TY_ENUM) ||
                     (is_flonum(expr->ty) && expr->ty->kind == ty->kind)) &&
        expr->ty->is_unsigned == ty->is_unsigned && expr->ty->size == ty->size)
        return expr;
    if (ty->kind == TY_LDOUBLE) check_ldouble(ty, expr->tok);
    /* fold casts of integer constants right away (keeps constant expressions simple) */
    if (expr->kind == ND_NUM && is_integer(expr->ty) && (is_integer(ty) || ty->kind == TY_PTR)) {
        Node *n = new_num(ty->kind == TY_PTR ? expr->val : wrap_int(expr->val, ty), ty, expr->tok);
        return n;
    }
    Node *n = new_node(ND_CAST, expr->tok);
    n->lhs = expr;
    n->ty = ty;
    return n;
}

static int is_bitfield(Node *n) { return n->kind == ND_MEMBER && n->member->is_bitfield; }

/* The promoted type of an expression: integer promotions, including the special rule
 * for bit-fields (a bit-field narrower than int promotes to int). */
static Type *promoted_type(Node *n) {
    if (is_bitfield(n)) {
        Member *m = n->member;
        Type *t = m->ty->kind == TY_ENUM ? m->ty->enum_base : m->ty;
        if (m->bit_width < 32) return ty_int;
        if (m->bit_width == 32) return t->is_unsigned ? ty_uint : ty_int;
        return t;
    }
    return integer_promote(n->ty);
}

/* Value of an expression as an rvalue: arrays and functions decay to pointers. */
static Node *rvalue(Node *n) {
    if (!n->ty) return n;
    if (n->ty->kind == TY_ARRAY) {
        Node *a = new_unary(ND_ADDR, n, pointer_to(n->ty->base), n->tok);
        return a;
    }
    if (n->ty->kind == TY_FUNC) return new_unary(ND_ADDR, n, pointer_to(n->ty), n->tok);
    return n;
}

static Node *promote(Node *n) {
    n = rvalue(n);
    if (is_integer(n->ty)) return new_cast(n, promoted_type(n));
    return n;
}

static int is_null_constant(Node *n) {
    while (n->kind == ND_CAST && (n->ty->kind == TY_PTR && n->ty->base->kind == TY_VOID)) n = n->lhs;
    if (n->kind == ND_NUM && (is_integer(n->ty) || n->ty->kind == TY_PTR) && n->val == 0) return 1;
    int ok = 1;
    if (is_integer(n->ty) && (n->kind == ND_NUM || n->kind == ND_CAST || n->kind == ND_SUB || n->kind == ND_MUL)) {
        int64_t v = const_expr_value(n, &ok);
        return ok && v == 0;
    }
    return 0;
}

static int is_lvalue(Node *n) {
    switch (n->kind) {
    case ND_VAR: case ND_DEREF: case ND_MEMBER: return 1;
    case ND_COMMA: return 0;
    default: return 0;
    }
}

/* ---- local variables ------------------------------------------------------------------- */
static Obj *new_lvar(char *name, Type *ty, Token *tok) {
    Obj *v = aalloc(sizeof *v);
    v->name = name;
    v->ty = ty;
    v->tok = tok;
    v->is_local = 1;
    v->align = ty->align;
    if (cur_fn) {
        v->next = cur_fn->locals;
        cur_fn->locals = v;
    }
    return v;
}

static Obj *new_temp(Type *ty, Token *tok) {
    Obj *v = new_lvar("", ty, tok);
    v->is_used = 1;
    return v;
}

static void add_global(Obj *v) {
    if (globals_tail) globals_tail->next = v;
    else globals_head = v;
    globals_tail = v;
}

static Obj *new_gvar(char *name, Type *ty, Token *tok) {
    Obj *v = aalloc(sizeof *v);
    v->name = name;
    v->asm_name = name;
    v->ty = ty;
    v->tok = tok;
    v->align = ty->align;
    add_global(v);
    return v;
}

static Obj *new_anon_gvar(Type *ty, Token *tok) {
    Obj *v = new_gvar("", ty, tok);
    v->asm_name = new_unique("C");
    v->is_static = 1;
    v->is_definition = 1;
    return v;
}

static Obj *new_string_literal(char *p, int size, Type *ty, Token *tok) {
    Obj *v = new_anon_gvar(ty, tok);
    v->asm_name = new_unique("S");
    v->init_data = p;
    v->is_string_lit = 1;
    (void)size;
    return v;
}

/* ---- forward declarations ---------------------------------------------------------------- */
static Type *declspec(Token **rest, Token *tok, VarAttr *attr);
static Type *declarator(Token **rest, Token *tok, Type *ty, Token **name);
static Type *abstract_declarator(Token **rest, Token *tok, Type *ty);
static Type *typename(Token **rest, Token *tok);
static Node *declaration(Token **rest, Token *tok, Type *base, VarAttr *attr);
static int is_typename(Token *tok);
static Node *compound_stmt(Token **rest, Token *tok);
static Node *stmt(Token **rest, Token *tok);
static Node *expr(Token **rest, Token *tok);
static Node *assign(Token **rest, Token *tok);
static Node *conditional(Token **rest, Token *tok);
static Node *cast_expr(Token **rest, Token *tok);
static Node *unary(Token **rest, Token *tok);
static Node *postfix(Token **rest, Token *tok);
static Node *primary(Token **rest, Token *tok);
static Node *new_add(Node *l, Node *r, Token *tok);
static Node *new_sub(Node *l, Node *r, Token *tok);
static Node *new_assign(Node *l, Node *r, Token *tok);
static Node *compound_assign(NodeKind op, Node *l, Node *r, Token *tok);
static Node *binary_op(NodeKind kind, Node *l, Node *r, Token *tok);
static int64_t const_expr(Token **rest, Token *tok);
static const char *assign_what;
static Token *skip_attributes(Token *tok, VarAttr *attr, Type **ty);
static Token *function_def(Token *tok, Type *ty, Token *name, VarAttr *attr);
static Node *lvar_initializer(Token **rest, Token *tok, Obj *var);
static void gvar_initializer(Token **rest, Token *tok, Obj *var);
static Node *to_bool(Node *n);
static Node *logor(Token **rest, Token *tok);
static Node *postfix_rest(Token **rest, Token *tok, Node *n);

/* ---- attributes ------------------------------------------------------------------------ */
/* __attribute__((...)): aligned(N) and packed are interpreted; everything else (format,
 * noreturn, unused, ...) is accepted and ignored. */
static Token *skip_attributes(Token *tok, VarAttr *attr, Type **ty) {
    for (;;) {
        if (equal(tok, "__attribute__") || equal(tok, "__attribute")) {
            tok = skip(tok->next, "(");
            tok = skip(tok, "(");
            while (!equal(tok, ")")) {
                if (tok->kind == TK_EOF) syntax_error(tok, "unterminated __attribute__");
                Token *name = tok;
                char *n = tok_str(tok);
                tok = tok->next;
                if (!strcmp(n, "aligned") || !strcmp(n, "__aligned__")) {
                    int a = 16;
                    if (equal(tok, "(")) {
                        a = (int)const_expr(&tok, tok->next);
                        tok = skip(tok, ")");
                    }
                    if (attr && a > attr->align) attr->align = a;
                    if (!attr && ty && *ty && (*ty)->align < a) {
                        Type *c = copy_type(*ty);
                        c->align = a;
                        *ty = c;
                    }
                } else if (!strcmp(n, "packed") || !strcmp(n, "__packed__")) {
                    if (attr) attr->packed = 1;
                } else if (equal(tok, "(")) {
                    int depth = 0;
                    for (;;) {
                        if (tok->kind == TK_EOF) syntax_error(name, "unterminated attribute");
                        if (equal(tok, "(")) depth++;
                        if (equal(tok, ")") && --depth == 0) break;
                        tok = tok->next;
                    }
                    tok = tok->next;
                }
                if (!consume(&tok, tok, ",")) break;
            }
            tok = skip(tok, ")");
            tok = skip(tok, ")");
            continue;
        }
        if (equal(tok, "asm") || equal(tok, "__asm__") || equal(tok, "__asm")) {
            /* int x asm("name"): an assembler label */
            if (equal(tok->next, "(") && tok->next->next->kind == TK_STR && equal(tok->next->next->next, ")")) {
                tok = tok->next->next->next->next;
                continue;
            }
        }
        return tok;
    }
}

/* ---- declaration specifiers ---------------------------------------------------------------- */
static Type *struct_decl(Token **rest, Token *tok, int is_union);
static Type *enum_specifier(Token **rest, Token *tok);
static Type *typeof_specifier(Token **rest, Token *tok);

static Type *va_list_type(void) {
    static Type *t;
    if (!t) {
        /* struct { unsigned gp_offset, fp_offset; void *overflow_arg_area, *reg_save_area; } [1] */
        Type *s = struct_type();
        s->size = 24;
        s->align = 8;
        s->is_complete = 1;
        Member *m[4];
        Type *tys[4] = {ty_uint, ty_uint, pointer_to(ty_void), pointer_to(ty_void)};
        int offs[4] = {0, 4, 8, 16};
        for (int i = 0; i < 4; i++) {
            m[i] = calloc(1, sizeof(Member));
            m[i]->ty = tys[i];
            m[i]->offset = offs[i];
            m[i]->align = tys[i]->align;
            m[i]->idx = i;
            if (i) m[i - 1]->next = m[i];
        }
        s->members = m[0];
        t = malloc(sizeof(Type));
        Type *a = array_of(s, 1);
        *t = *a;
        /* persist beyond the arena: copy the struct too */
        Type *sc = malloc(sizeof(Type));
        *sc = *s;
        t->base = sc;
    }
    return t;
}

static int is_typename(Token *tok) {
    static const char *kw[] = {
        "void", "_Bool", "char", "short", "int", "long", "struct", "union", "typedef",
        "enum", "static", "extern", "_Alignas", "signed", "unsigned", "const", "volatile",
        "auto", "register", "restrict", "__restrict", "__restrict__", "_Noreturn", "float",
        "double", "typeof", "__typeof__", "__typeof", "inline", "__inline", "__inline__",
        "_Thread_local", "__const", "__volatile", "__volatile__", "__signed", "__signed__",
        "__builtin_va_list", "__attribute__", "__attribute", "_Atomic", "_Complex",
        "__extension__", "__int128", "_Float128",
    };
    if (tok->kind == TK_KEYWORD) {
        for (size_t i = 0; i < sizeof kw / sizeof *kw; i++)
            if (equal(tok, kw[i])) return 1;
        return 0;
    }
    if (tok->kind != TK_IDENT) return 0;
    Binding *b = find_ident(tok);
    return b && b->kind == B_TYPEDEF;
}

enum {
    VOID = 1 << 0, BOOL = 1 << 2, CHAR = 1 << 4, SHORT = 1 << 6, INT = 1 << 8, LONG = 1 << 10,
    FLOAT = 1 << 12, DOUBLE = 1 << 14, OTHER = 1 << 16, SIGNED = 1 << 17, UNSIGNED = 1 << 18,
};

static Type *declspec(Token **rest, Token *tok, VarAttr *attr) {
    Type *ty = ty_int;
    int counter = 0;
    Token *start = tok;
    while (is_typename(tok)) {
        if (equal(tok, "typedef") || equal(tok, "static") || equal(tok, "extern") ||
            equal(tok, "inline") || equal(tok, "__inline") || equal(tok, "__inline__") ||
            equal(tok, "_Thread_local") || equal(tok, "_Noreturn") || equal(tok, "register") ||
            equal(tok, "auto")) {
            if (!attr) {
                error_tok(tok, "storage class specifier '%.*s' is not allowed in this context", tok->len, tok->loc);
            } else if (equal(tok, "typedef")) attr->is_typedef = 1;
            else if (equal(tok, "static")) attr->is_static = 1;
            else if (equal(tok, "extern")) attr->is_extern = 1;
            else if (equal(tok, "_Thread_local")) {
                attr->is_thread_local = 1;
                error_tok(tok, "_Thread_local is not supported by this compiler (use pthread_getspecific)");
            } else if (equal(tok, "_Noreturn")) attr->is_noreturn = 1;
            else if (equal(tok, "register")) attr->is_register = 1;
            else if (equal(tok, "auto")) ;
            else attr->is_inline = 1;
            if (attr && attr->is_typedef + attr->is_static + attr->is_extern > 1)
                error_tok(tok, "multiple storage classes in declaration specifiers");
            tok = tok->next;
            continue;
        }
        if (equal(tok, "const") || equal(tok, "volatile") || equal(tok, "restrict") ||
            equal(tok, "__restrict") || equal(tok, "__restrict__") || equal(tok, "__const") ||
            equal(tok, "__volatile") || equal(tok, "__volatile__") || equal(tok, "__extension__")) {
            tok = tok->next;
            continue;
        }
        if (equal(tok, "_Atomic")) {
            error_tok(tok, "_Atomic is not supported");
            tok = tok->next;
            if (equal(tok, "(")) {
                ty = typename(&tok, tok->next);
                tok = skip(tok, ")");
                counter += OTHER;
            }
            continue;
        }
        if (equal(tok, "_Complex")) {
            error_tok(tok, "_Complex is not supported");
            tok = tok->next;
            continue;
        }
        if (equal(tok, "__int128") || equal(tok, "_Float128")) {
            error_tok(tok, "'%.*s' is not supported", tok->len, tok->loc);
            tok = tok->next;
            counter += LONG * 2;
            continue;
        }
        if (equal(tok, "__attribute__") || equal(tok, "__attribute")) {
            tok = skip_attributes(tok, attr, NULL);
            continue;
        }
        if (equal(tok, "_Alignas")) {
            tok = skip(tok->next, "(");
            int a;
            if (is_typename(tok)) a = typename(&tok, tok)->align;
            else a = (int)const_expr(&tok, tok);
            tok = skip(tok, ")");
            if (attr && a > attr->align) attr->align = a;
            continue;
        }
        Binding *td = tok->kind == TK_IDENT ? find_ident(tok) : NULL;
        if (equal(tok, "struct") || equal(tok, "union") || equal(tok, "enum") || equal(tok, "typeof") ||
            equal(tok, "__typeof__") || equal(tok, "__typeof") || equal(tok, "__builtin_va_list") ||
            (td && td->kind == B_TYPEDEF)) {
            if (counter) break;     /* "int T" where T is a typedef name: T is the declarator */
            if (equal(tok, "struct")) ty = struct_decl(&tok, tok->next, 0);
            else if (equal(tok, "union")) ty = struct_decl(&tok, tok->next, 1);
            else if (equal(tok, "enum")) ty = enum_specifier(&tok, tok->next);
            else if (equal(tok, "__builtin_va_list")) {
                ty = va_list_type();
                tok = tok->next;
            } else if (tok->kind == TK_KEYWORD) ty = typeof_specifier(&tok, tok->next);
            else {
                ty = td->ty;
                tok = tok->next;
            }
            counter += OTHER;
            continue;
        }
        if (equal(tok, "void")) counter += VOID;
        else if (equal(tok, "_Bool")) counter += BOOL;
        else if (equal(tok, "char")) counter += CHAR;
        else if (equal(tok, "short")) counter += SHORT;
        else if (equal(tok, "int")) counter += INT;
        else if (equal(tok, "long")) counter += LONG;
        else if (equal(tok, "float")) counter += FLOAT;
        else if (equal(tok, "double")) counter += DOUBLE;
        else if (equal(tok, "signed") || equal(tok, "__signed") || equal(tok, "__signed__")) counter |= SIGNED;
        else if (equal(tok, "unsigned")) counter |= UNSIGNED;
        else break;
        switch (counter) {
        case VOID: ty = ty_void; break;
        case BOOL: ty = ty_bool; break;
        case CHAR: ty = ty_char; break;
        case SIGNED + CHAR: ty = ty_schar; break;
        case UNSIGNED + CHAR: ty = ty_uchar; break;
        case SHORT: case SHORT + INT: case SIGNED + SHORT: case SIGNED + SHORT + INT: ty = ty_short; break;
        case UNSIGNED + SHORT: case UNSIGNED + SHORT + INT: ty = ty_ushort; break;
        case INT: case SIGNED: case SIGNED + INT: ty = ty_int; break;
        case UNSIGNED: case UNSIGNED + INT: ty = ty_uint; break;
        case LONG: case LONG + INT: case SIGNED + LONG: case SIGNED + LONG + INT: ty = ty_long; break;
        case LONG + LONG: case LONG + LONG + INT: case SIGNED + LONG + LONG:
        case SIGNED + LONG + LONG + INT: ty = ty_llong; break;
        case UNSIGNED + LONG: case UNSIGNED + LONG + INT: ty = ty_ulong; break;
        case UNSIGNED + LONG + LONG: case UNSIGNED + LONG + LONG + INT: ty = ty_ullong; break;
        case FLOAT: ty = ty_float; break;
        case DOUBLE: ty = ty_double; break;
        case LONG + DOUBLE: ty = ty_ldouble; break;
        default:
            error_tok(tok, "invalid combination of type specifiers");
            break;
        }
        tok = tok->next;
    }
    if (!counter && tok == start) syntax_error(tok, "expected a type");
    *rest = tok;
    return ty;
}

static Type *typeof_specifier(Token **rest, Token *tok) {
    tok = skip(tok, "(");
    Type *ty;
    if (is_typename(tok)) ty = typename(&tok, tok);
    else {
        Node *n = expr(&tok, tok);
        ty = n->ty;
    }
    *rest = skip(tok, ")");
    return ty;
}

/* ---- declarators ---------------------------------------------------------------------- */
static Type *func_params(Token **rest, Token *tok, Type *ret) {
    Type *fn = func_type(ret);
    if (equal(tok, "void") && equal(tok->next, ")")) {
        *rest = tok->next->next;
        return fn;
    }
    if (equal(tok, ")")) {
        fn->is_oldstyle = 1;
        *rest = tok->next;
        return fn;
    }
    Type head = {0}, *cur = &head;
    for (;;) {
        if (equal(tok, "...")) {
            fn->is_variadic = 1;
            tok = skip(tok->next, ")");
            break;
        }
        if (!is_typename(tok)) {
            if (tok->kind == TK_IDENT && cur == &head) {
                syntax_error(tok, "old-style (K&R) parameter lists are not supported; write a prototype");
            }
            syntax_error(tok, "expected a parameter declaration");
        }
        VarAttr pattr = {0};
        Type *base = declspec(&tok, tok, &pattr);
        if (pattr.is_static || pattr.is_extern || pattr.is_typedef)
            error_tok(tok, "invalid storage class for parameter");
        Token *name = NULL;
        Type *t = declarator(&tok, tok, base, &name);
        tok = skip_attributes(tok, NULL, NULL);
        if (t->kind == TY_ARRAY) t = pointer_to(t->base);
        else if (t->kind == TY_FUNC) t = pointer_to(t);
        if (t->kind == TY_VOID) error_tok(name ? name : tok, "parameter has type void");
        t = copy_type(t);   /* origin keeps the identity of struct types */
        t->name = name;
        cur = cur->next = t;
        if (equal(tok, ")")) {
            tok = tok->next;
            break;
        }
        tok = skip(tok, ",");
    }
    fn->params = head.next;
    *rest = tok;
    return fn;
}

static Type *array_dims(Token **rest, Token *tok, Type *ty) {
    /* tok is after '[' */
    while (equal(tok, "static") || equal(tok, "const") || equal(tok, "restrict") || equal(tok, "volatile") ||
           equal(tok, "__restrict"))
        tok = tok->next;
    int len = -1;
    Token *lentok = tok;
    if (!equal(tok, "]")) {
        Node *n = conditional(&tok, tok);
        int ok = 1;
        int64_t v = is_integer(n->ty) ? const_expr_value(n, &ok) : (ok = 0, 0);
        if (!ok) {
            error_tok(lentok, "variable length arrays are not supported (array size must be a constant)");
            v = 1;
        } else if (v < 0) {
            error_tok(lentok, "size of array is negative");
            v = 1;
        } else if (v > 0x7fffffff) {
            error_tok(lentok, "size of array is too large");
            v = 1;
        }
        len = (int)v;
    }
    tok = skip(tok, "]");
    Type *base = ty;
    if (equal(tok, "[")) base = array_dims(&tok, tok->next, ty);
    else if (equal(tok, "(")) base = func_params(&tok, tok->next, ty);
    if (base->kind == TY_FUNC) error_tok(lentok, "declaration of an array of functions");
    if (base->size < 0 || base->kind == TY_VOID)
        error_tok(lentok, "array has incomplete element type '%s'", type_name(base));
    if (len >= 0 && base->size > 0 && (int64_t)len * base->size > 0x7fffffff) {
        error_tok(lentok, "size of array is too large");
        len = 1;
    }
    *rest = tok;
    return array_of(base, len);
}

static Type *type_suffix(Token **rest, Token *tok, Type *ty) {
    if (equal(tok, "(")) {
        Type *fn = func_params(rest, tok->next, ty);
        if (ty->kind == TY_FUNC) error_tok(tok, "function cannot return a function");
        if (ty->kind == TY_ARRAY) error_tok(tok, "function cannot return an array");
        return fn;
    }
    if (equal(tok, "[")) return array_dims(rest, tok->next, ty);
    *rest = tok;
    return ty;
}

static Type *pointers(Token **rest, Token *tok, Type *ty) {
    while (consume(&tok, tok, "*")) {
        ty = pointer_to(ty);
        for (;;) {
            if (equal(tok, "const") || equal(tok, "volatile") || equal(tok, "restrict") ||
                equal(tok, "__restrict") || equal(tok, "__restrict__") || equal(tok, "__const") ||
                equal(tok, "__volatile__") || equal(tok, "_Atomic"))
                tok = tok->next;
            else if (equal(tok, "__attribute__"))
                tok = skip_attributes(tok, NULL, NULL);
            else
                break;
        }
    }
    *rest = tok;
    return ty;
}

/* Skip a parenthesized group, returning the token after ')'. */
static Token *skip_parens(Token *tok) {
    int depth = 0;
    for (;;) {
        if (tok->kind == TK_EOF) syntax_error(tok, "unbalanced parentheses");
        if (equal(tok, "(")) depth++;
        else if (equal(tok, ")") && --depth == 0) return tok->next;
        tok = tok->next;
    }
}

/* attributes written right after a declarator's identifier ("int x __attribute__((aligned(8)))") */
static VarAttr declarator_attr;

/* declarator = pointers ("(" declarator ")" | ident)? type-suffix
 * For "(" declarator ")" the suffix after the parentheses applies first, so the inner
 * declarator is parsed again with the suffixed type as its base. */
static Type *declarator(Token **rest, Token *tok, Type *ty, Token **name) {
    ty = pointers(&tok, tok, ty);
    tok = skip_attributes(tok, NULL, NULL);
    if (equal(tok, "(") && !is_typename(tok->next) && !equal(tok->next, ")")) {
        Token *start = tok->next;
        Token *after = skip_parens(tok);
        ty = type_suffix(rest, after, ty);
        Token *dummy;
        return declarator(&dummy, start, ty, name);
    }
    if (name) *name = NULL;
    if (tok->kind == TK_IDENT) {
        if (name) *name = tok;
        tok = tok->next;
    }
    VarAttr da = {0};
    tok = skip_attributes(tok, &da, NULL);
    ty = type_suffix(rest, tok, ty);
    declarator_attr = da;
    return ty;
}

static Type *abstract_declarator(Token **rest, Token *tok, Type *ty) {
    Token *name;
    Type *t = declarator(rest, tok, ty, &name);
    if (name) error_tok(name, "unexpected identifier in type name");
    return t;
}

static Type *typename(Token **rest, Token *tok) {
    Type *ty = declspec(&tok, tok, NULL);
    return abstract_declarator(rest, tok, ty);
}

/* ---- struct and union ---------------------------------------------------------------------- */
static Member *new_member(Type *ty, Token *name) {
    Member *m = aalloc(sizeof *m);
    m->ty = ty;
    m->name = name;
    m->align = ty->align;
    return m;
}

static void struct_layout(Type *ty, Token *tok) {
    int64_t bits = 0;
    int align = 1;
    int is_union = ty->kind == TY_UNION;
    int64_t usize = 0;
    for (Member *m = ty->members; m; m = m->next) {
        if (m->is_bitfield) {
            int unit = m->ty->size * 8;
            if (is_union) bits = 0;
            if (m->bit_width == 0) {
                bits = align_to(bits, unit);
                m->offset = (int)(bits / 8);
                continue;
            }
            if (bits / unit != (bits + m->bit_width - 1) / unit) bits = align_to(bits, unit);
            m->offset = (int)(bits / unit * m->ty->size);
            m->bit_offset = (int)(bits - (int64_t)m->offset * 8);
            bits += m->bit_width;
            if (m->name && m->align > align) align = m->align;
            if (is_union && (bits + 7) / 8 > usize) usize = (bits + 7) / 8;
            continue;
        }
        if (is_union) bits = 0;
        bits = align_to(bits, (uint64_t)m->align * 8);
        m->offset = (int)(bits / 8);
        if (m->ty->size > 0) bits += (int64_t)m->ty->size * 8;
        if (m->align > align) align = m->align;
        if (is_union && m->ty->size > usize) usize = m->ty->size;
    }
    int64_t size = is_union ? usize : (bits + 7) / 8;
    if (ty->align > align) align = ty->align;
    ty->align = align;
    size = align_to(size, align);
    if (size > 0x7fffffff) {
        error_tok(tok, "structure is too large");
        size = 0;
    }
    ty->size = (int)size;
    ty->is_complete = 1;
}

static Type *struct_decl(Token **rest, Token *tok, int is_union) {
    VarAttr sattr = {0};
    tok = skip_attributes(tok, &sattr, NULL);
    Token *tag = NULL;
    if (tok->kind == TK_IDENT) {
        tag = tok;
        tok = tok->next;
    }
    if (tag && !equal(tok, "{")) {
        /* reference to a tagged type; declares an incomplete one if unknown
         * ("struct S;" alone always declares a new one in the current scope) */
        Binding *b = find_tag(tag);
        int declaration_only = equal(tok, ";");
        if (b && (!declaration_only || b->depth == scope_depth)) {
            if ((b->ty->kind == TY_UNION) != is_union || b->ty->kind == TY_ENUM)
                error_tok(tag, "'%.*s' defined as wrong kind of tag", tag->len, tag->loc);
            *rest = tok;
            return b->ty;
        }
        Type *ty = struct_type();
        ty->kind = is_union ? TY_UNION : TY_STRUCT;
        ty->tag = tag;
        Binding *nb = bind(&tag_map, &scope->tags, tag, B_TAG);
        nb->ty = ty;
        *rest = tok;
        return ty;
    }
    tok = skip(tok, "{");
    Type *ty = NULL;
    if (tag) {
        Binding *b = find_tag(tag);
        if (b && b->depth == scope_depth) {
            if ((b->ty->kind == TY_UNION) != is_union || b->ty->kind == TY_ENUM)
                error_tok(tag, "'%.*s' defined as wrong kind of tag", tag->len, tag->loc);
            else if (b->ty->size >= 0)
                error_tok(tag, "redefinition of '%s %.*s'", is_union ? "union" : "struct", tag->len, tag->loc);
            else
                ty = b->ty;
        }
    }
    if (!ty) {
        ty = struct_type();
        ty->kind = is_union ? TY_UNION : TY_STRUCT;
        ty->tag = tag;
        if (tag) {
            Binding *nb = bind(&tag_map, &scope->tags, tag, B_TAG);
            nb->ty = ty;
        }
    }
    /* members */
    Member head = {0}, *cur = &head;
    int idx = 0;
    while (!equal(tok, "}")) {
        if (tok->kind == TK_EOF) syntax_error(tok, "expected '}' at end of input");
        if (equal(tok, "_Static_assert")) {
            /* handled like a declaration */
            Token *t = tok;
            tok = skip(tok->next, "(");
            int64_t v = const_expr(&tok, tok);
            if (equal(tok, ",")) tok = tok->next->next;
            tok = skip(tok, ")");
            tok = skip(tok, ";");
            if (!v) error_tok(t, "static assertion failed");
            continue;
        }
        if (equal(tok, ";")) {
            tok = tok->next;
            continue;
        }
        VarAttr mattr = {0};
        Type *base = declspec(&tok, tok, &mattr);
        if (mattr.is_typedef || mattr.is_static || mattr.is_extern)
            error_tok(tok, "storage class in a struct member declaration");
        /* anonymous struct/union member */
        if ((base->kind == TY_STRUCT || base->kind == TY_UNION) && equal(tok, ";")) {
            Member *m = new_member(base, NULL);
            m->idx = idx++;
            if (sattr.packed) m->align = 1;
            if (mattr.align > m->align) m->align = mattr.align;
            cur = cur->next = m;
            tok = tok->next;
            continue;
        }
        int first = 1;
        while (!consume(&tok, tok, ";")) {
            if (!first) tok = skip(tok, ",");
            first = 0;
            Token *name = NULL;
            memset(&declarator_attr, 0, sizeof declarator_attr);
            Type *mt = equal(tok, ":") ? base : declarator(&tok, tok, base, &name);
            VarAttr a2 = mattr;
            a2.packed |= declarator_attr.packed;
            if (declarator_attr.align > a2.align) a2.align = declarator_attr.align;
            tok = skip_attributes(tok, &a2, NULL);
            Member *m = new_member(mt, name);
            m->idx = idx++;
            if (a2.packed || sattr.packed) m->align = 1;
            if (a2.align > m->align) m->align = a2.align;
            if (consume(&tok, tok, ":")) {
                Token *wt = tok;
                int64_t w = const_expr(&tok, tok);
                if (!is_integer(mt)) {
                    error_tok(wt, "bit-field '%s' has invalid type", name ? tok_str(name) : "<anonymous>");
                    mt = m->ty = ty_int;
                }
                if (w < 0 || w > mt->size * 8) {
                    error_tok(wt, "width of bit-field '%s' (%ld bits) exceeds its type", name ? tok_str(name) : "<anonymous>", (long)w);
                    w = 1;
                }
                if (w == 0 && name) error_tok(wt, "zero width for bit-field '%.*s'", name->len, name->loc);
                m->is_bitfield = 1;
                m->bit_width = (int)w;
                tok = skip_attributes(tok, &a2, NULL);
            }
            if (mt->kind == TY_FUNC) error_tok(name ? name : tok, "field declared as a function");
            if (mt->kind == TY_ARRAY && mt->array_len < 0) {
                /* flexible array member: must be last */
                if (!equal(tok, ";") || !equal(tok->next, "}"))
                    error_tok(name ? name : tok, "flexible array member not at end of struct");
                m->ty = array_of(mt->base, 0);
                m->ty->array_len = 0;
                m->ty->size = 0;
                ty->is_flexible = 1;
            } else if (mt->size < 0 || mt->kind == TY_VOID) {
                error_tok(name ? name : tok, "field '%s' has incomplete type", name ? tok_str(name) : "");
                m->ty = ty_int;
            }
            cur = cur->next = m;
        }
    }
    tok = tok->next;
    VarAttr tattr = sattr;
    tok = skip_attributes(tok, &tattr, NULL);
    ty->members = head.next;
    if (tattr.packed && !sattr.packed) {
        /* "struct S {...} __attribute__((packed))": every member gets alignment 1 */
        for (Member *m = ty->members; m; m = m->next) m->align = 1;
    }
    if (tattr.packed) {
        ty->is_packed = 1;
        for (Member *m = ty->members; m; m = m->next)
            if (m->is_bitfield) error_tok(m->name ? m->name : tag ? tag : tok, "bit-fields in packed structs are not supported");
    }
    if (tattr.align > ty->align) ty->align = tattr.align;
    struct_layout(ty, tag ? tag : tok);
    *rest = tok;
    return ty;
}

/* ---- enum ------------------------------------------------------------------------------------ */
static Type *enum_specifier(Token **rest, Token *tok) {
    tok = skip_attributes(tok, NULL, NULL);
    Token *tag = NULL;
    if (tok->kind == TK_IDENT) {
        tag = tok;
        tok = tok->next;
    }
    if (tag && !equal(tok, "{")) {
        Binding *b = find_tag(tag);
        if (b) {
            if (b->ty->kind != TY_ENUM) error_tok(tag, "'%.*s' defined as wrong kind of tag", tag->len, tag->loc);
            *rest = tok;
            return b->ty;
        }
        /* forward-declared enum (gcc extension): treated as complete */
        Type *ty = enum_type();
        ty->tag = tag;
        Binding *nb = bind(&tag_map, &scope->tags, tag, B_TAG);
        nb->ty = ty;
        *rest = tok;
        return ty;
    }
    Type *ty = enum_type();
    ty->tag = tag;
    tok = skip(tok, "{");
    int64_t val = 0, minv = 0, maxv = 0;
    int first = 1;
    while (!equal(tok, "}")) {
        if (!first) {
            tok = skip(tok, ",");
            if (equal(tok, "}")) break;
        }
        first = 0;
        Token *name = tok;
        get_ident(tok);
        tok = skip_attributes(tok->next, NULL, NULL);
        if (equal(tok, "=")) val = const_expr(&tok, tok->next);
        if (val < INT32_MIN || val > UINT32_MAX) {
            /* gcc allows enumerators that need 64 bits; so do we */
        }
        Binding *b = find_ident(name);
        if (b && b->depth == scope_depth) error_tok(name, "redeclaration of '%.*s'", name->len, name->loc);
        b = bind_ident(name, B_ENUMCONST);
        b->val = val;
        b->ty = (val >= INT32_MIN && val <= INT32_MAX) ? ty_int : val >= 0 && (uint64_t)val <= UINT32_MAX ? ty_uint : ty_long;
        if (val < minv) minv = val;
        if (val > maxv) maxv = val;
        val++;
    }
    tok = tok->next;
    /* underlying type, like gcc: unsigned int if no value is negative, else int; wider
     * types when the values need them */
    if (minv >= 0) ty->enum_base = maxv <= UINT32_MAX ? ty_uint : ty_ulong;
    else ty->enum_base = (minv >= INT32_MIN && maxv <= INT32_MAX) ? ty_int : ty_long;
    ty->size = ty->enum_base->size;
    ty->align = ty->enum_base->align;
    ty->is_unsigned = ty->enum_base->is_unsigned;
    if (tag) {
        Binding *b = find_tag(tag);
        if (b && b->depth == scope_depth && b->ty->kind == TY_ENUM && b->ty->members == NULL) {
            *b->ty = *ty;   /* complete a forward declaration */
            ty = b->ty;
        } else {
            Binding *nb = bind(&tag_map, &scope->tags, tag, B_TAG);
            nb->ty = ty;
        }
    }
    *rest = skip_attributes(tok, NULL, NULL);
    return ty;
}

/* ---- initializers ------------------------------------------------------------------------- */
typedef struct Init Init;
struct Init {
    Type *ty;
    Token *tok;
    Node *expr;
    Init **children;
    int nchildren;          /* arrays: allocated; for unknown size grows */
    int is_flexible;        /* array of unknown length */
    Member *mem;            /* union: the initialized member */
};

static Init *new_init(Type *ty, int is_flexible) {
    Init *init = aalloc(sizeof *init);
    init->ty = ty;
    if (ty->kind == TY_ARRAY) {
        if (is_flexible && ty->array_len < 0) {
            init->is_flexible = 1;
            return init;
        }
        int n = ty->array_len < 0 ? 0 : ty->array_len;
        init->children = aalloc(sizeof(Init *) * (n ? n : 1));
        init->nchildren = n;
        return init;
    }
    if (ty->kind == TY_STRUCT || ty->kind == TY_UNION) {
        int n = 0;
        for (Member *m = ty->members; m; m = m->next) n++;
        init->children = aalloc(sizeof(Init *) * (n ? n : 1));
        init->nchildren = n;
        return init;
    }
    return init;
}

static Init *array_child(Init *init, int i) {
    if (init->is_flexible) {
        if (i >= init->nchildren) {
            int n = init->nchildren ? init->nchildren : 4;
            while (n <= i) n *= 2;
            Init **c = aalloc(sizeof(Init *) * n);
            if (init->nchildren) memcpy(c, init->children, sizeof(Init *) * init->nchildren);
            init->children = c;
            init->nchildren = n;
        }
    }
    if (!init->children[i]) init->children[i] = new_init(init->ty->base, 0);
    return init->children[i];
}

static Init *member_child(Init *init, Member *m) {
    if (!init->children[m->idx]) {
        /* a flexible array member initialized statically (gcc extension) */
        init->children[m->idx] = new_init(m->ty, 0);
    }
    return init->children[m->idx];
}

static int flex_max;    /* largest index used in the current unknown-size array */

static void initializer2(Token **rest, Token *tok, Init *init);

static void skip_excess(Token **rest, Token *tok) {
    if (equal(tok, "{")) {
        tok = tok->next;
        while (!equal(tok, "}")) {
            if (tok->kind == TK_EOF) syntax_error(tok, "expected '}'");
            skip_excess(&tok, tok);
            if (!consume(&tok, tok, ",")) break;
        }
        *rest = skip(tok, "}");
        return;
    }
    assign(rest, tok);
}

static int is_char_type(Type *t) { return t->kind == TY_CHAR || (t->kind == TY_INT && t->size == 4) || t->kind == TY_SHORT; }

static int is_string_for(Token *tok, Type *ty) {
    if (tok->kind != TK_STR || ty->kind != TY_ARRAY) return 0;
    Type *e = ty->base;
    if (!is_char_type(e)) return 0;
    Type *se = tok->ty->base;
    return se->size == e->size;
}

/* Adjacent string literals concatenate (translation phase 6). */
static Token *string_literal(Token **rest, Token *tok) {
    if (tok->next->kind != TK_STR) {
        *rest = tok->next;
        return tok;
    }
    Type *elem = tok->ty->base;
    for (Token *t = tok->next; t->kind == TK_STR; t = t->next)
        if (t->ty->base->size > elem->size) elem = t->ty->base;
    int esz = elem->size;
    int n = 0;
    for (Token *t = tok; t->kind == TK_STR; t = t->next) n += t->ty->array_len - 1;
    char *buf = aalloc((size_t)(n + 1) * esz);
    int pos = 0;
    Token *t = tok;
    for (; t->kind == TK_STR; t = t->next) {
        int ts = t->ty->base->size, cnt = t->ty->array_len - 1;
        if (ts != esz && ts != 1)
            error_tok(t, "concatenation of string literals with different encodings");
        for (int i = 0; i < cnt; i++) {
            uint32_t c = 0;
            memcpy(&c, t->str + (size_t)i * ts, ts);
            memcpy(buf + (size_t)pos * esz, &c, esz);
            pos++;
        }
    }
    Token *r = copy_token(tok);
    r->str = buf;
    r->strsize = (n + 1) * esz;
    r->ty = array_of(elem, n + 1);
    *rest = t;
    return r;
}

static void string_initializer(Token **rest, Token *tok, Init *init) {
    Token *st = string_literal(rest, tok);
    int n = st->ty->array_len;
    int esz = init->ty->base->size;
    if (init->is_flexible) {
        array_child(init, n - 1);
        if (n - 1 > flex_max) flex_max = n - 1;
    } else if (n > init->nchildren) {
        if (n - 1 > init->nchildren)
            warn_tok(tok, "initializer-string for array of '%s' is too long", type_name(init->ty->base));
        n = init->nchildren;
    }
    for (int i = 0; i < n; i++) {
        uint32_t c = 0;
        memcpy(&c, st->str + (size_t)i * esz, esz);
        int64_t v = c;
        Init *ch = array_child(init, i);
        ch->expr = new_num(wrap_int(v, init->ty->base), init->ty->base, tok);
    }
}

static int designation(Token **rest, Token *tok, Init *init);

static Token *expect_designated_value(Token *tok) {
    if (equal(tok, "=")) return tok->next;
    error_tok(tok, "expected '=' after designator");
    return tok;
}

/* [ index ] or [ lo ... hi ] (gcc range) */
static void array_designator(Token **rest, Token *tok, Init *init, int64_t *lo, int64_t *hi) {
    Token *start = tok;
    *lo = const_expr(&tok, tok->next);
    *hi = *lo;
    if (equal(tok, "...")) *hi = const_expr(&tok, tok->next);
    *rest = skip(tok, "]");
    if (*lo < 0 || *hi < *lo || (!init->is_flexible && *hi >= init->ty->array_len)) {
        error_tok(start, "array index in initializer exceeds array bounds");
        *lo = *hi = 0;
    }
}

static Member *find_member_name(Type *ty, Token *name);

static Init *copy_init(Init *i) {
    if (!i) return NULL;
    Init *n = aalloc(sizeof *n);
    *n = *i;
    if (i->nchildren) {
        n->children = aalloc(sizeof(Init *) * i->nchildren);
        for (int k = 0; k < i->nchildren; k++) n->children[k] = copy_init(i->children[k]);
    }
    return n;
}

/* A designator chain followed by "= initializer". Returns the index (array) or member
 * index (struct) designated at this level, for continuing the list after it. */
static int designation(Token **rest, Token *tok, Init *init) {
    if (equal(tok, "[")) {
        if (init->ty->kind != TY_ARRAY) syntax_error(tok, "array index in non-array initializer");
        int64_t lo, hi;
        array_designator(&tok, tok, init, &lo, &hi);
        Init *first = array_child(init, (int)lo);
        if (equal(tok, "[") || equal(tok, ".")) designation(&tok, tok, first);
        else {
            tok = expect_designated_value(tok);
            initializer2(&tok, tok, first);
        }
        for (int64_t i = lo + 1; i <= hi; i++) {
            array_child(init, (int)i);
            init->children[i] = copy_init(first);
        }
        if (init->is_flexible && hi > flex_max) flex_max = (int)hi;
        *rest = tok;
        return (int)hi;
    }
    if (equal(tok, ".")) {
        if (init->ty->kind != TY_STRUCT && init->ty->kind != TY_UNION)
            syntax_error(tok, "field name not in record or union initializer");
        Token *name = tok->next;
        get_ident(name);
        Member *m = find_member_name(init->ty, name);
        if (!m) syntax_error(name, "'%s' has no member named '%.*s'", type_name(init->ty), name->len, name->loc);
        tok = name->next;
        /* an anonymous member that contains the name: designate inside it */
        if (!m->name) {
            Init *ch = member_child(init, m);
            if (init->ty->kind == TY_UNION) init->mem = m;
            Token *t2 = copy_token(name);
            t2->next = name->next;
            /* re-run with ".name" against the anonymous member */
            Token *dot = copy_token(name);
            dot->loc = ".";
            dot->len = 1;
            dot->kind = TK_PUNCT;
            dot->next = name;
            designation(&tok, dot, ch);
            *rest = tok;
            return m->idx;
        }
        Init *ch = member_child(init, m);
        if (init->ty->kind == TY_UNION) {
            if (init->mem && init->mem != m) {
                for (int i = 0; i < init->nchildren; i++) init->children[i] = NULL;
                ch = member_child(init, m);
            }
            init->mem = m;
        }
        if (equal(tok, "[") || equal(tok, ".")) designation(&tok, tok, ch);
        else {
            tok = expect_designated_value(tok);
            initializer2(&tok, tok, ch);
        }
        *rest = tok;
        return m->idx;
    }
    syntax_error(tok, "expected a designator");
}

static Member *member_by_index(Type *ty, int idx) {
    for (Member *m = ty->members; m; m = m->next)
        if (m->idx == idx) return m;
    return NULL;
}

/* skip unnamed bit-fields: they take no initializer */
static Member *next_init_member(Member *m) {
    while (m && m->is_bitfield && !m->name) m = m->next;
    return m;
}

static void array_init_braced(Token **rest, Token *tok, Init *init) {
    tok = skip(tok, "{");
    int i = 0;
    int first = 1;
    while (!consume(rest, tok, "}")) {
        if (!first) {
            tok = skip(tok, ",");
            if (consume(rest, tok, "}")) return;
        }
        first = 0;
        if (equal(tok, "[")) {
            i = designation(&tok, tok, init) + 1;
            continue;
        }
        if (!init->is_flexible && i >= init->ty->array_len) {
            warn_tok(tok, "excess elements in array initializer");
            skip_excess(&tok, tok);
            continue;
        }
        Init *ch = array_child(init, i);
        if (init->is_flexible && i > flex_max) flex_max = i;
        initializer2(&tok, tok, ch);
        i++;
    }
}

static void array_init_unbraced(Token **rest, Token *tok, Init *init) {
    int i = 0;
    int first = 1;
    for (; (init->is_flexible || i < init->ty->array_len) && !equal(tok, "}"); i++) {
        if (!first) {
            if (!equal(tok, ",")) break;
            if (equal(tok->next, "}") || equal(tok->next, ".") || equal(tok->next, "[")) break;
            tok = tok->next;
        }
        first = 0;
        Init *ch = array_child(init, i);
        if (init->is_flexible && i > flex_max) flex_max = i;
        initializer2(&tok, tok, ch);
    }
    *rest = tok;
}

static void struct_init_braced(Token **rest, Token *tok, Init *init) {
    tok = skip(tok, "{");
    Member *m = next_init_member(init->ty->members);
    int first = 1;
    while (!consume(rest, tok, "}")) {
        if (!first) {
            tok = skip(tok, ",");
            if (consume(rest, tok, "}")) return;
        }
        first = 0;
        if (equal(tok, ".") || equal(tok, "[")) {
            int idx = designation(&tok, tok, init);
            m = next_init_member(member_by_index(init->ty, idx));
            if (m) m = next_init_member(m->next);
            continue;
        }
        /* obsolete gcc form "name: value" */
        if (tok->kind == TK_IDENT && equal(tok->next, ":")) {
            Member *mm = find_member_name(init->ty, tok);
            if (!mm) syntax_error(tok, "unknown field '%.*s'", tok->len, tok->loc);
            initializer2(&tok, tok->next->next, member_child(init, mm));
            m = next_init_member(mm->next);
            continue;
        }
        if (!m) {
            warn_tok(tok, "excess elements in struct initializer");
            skip_excess(&tok, tok);
            continue;
        }
        initializer2(&tok, tok, member_child(init, m));
        m = next_init_member(m->next);
    }
}

static void struct_init_unbraced(Token **rest, Token *tok, Init *init) {
    int first = 1;
    for (Member *m = next_init_member(init->ty->members); m && !equal(tok, "}"); m = next_init_member(m->next)) {
        if (!first) {
            if (!equal(tok, ",")) break;
            if (equal(tok->next, "}") || equal(tok->next, ".") || equal(tok->next, "[")) break;
            tok = tok->next;
        }
        first = 0;
        initializer2(&tok, tok, member_child(init, m));
    }
    *rest = tok;
}

static void union_init(Token **rest, Token *tok, Init *init) {
    if (equal(tok, "{")) {
        tok = tok->next;
        if (equal(tok, ".")) {
            designation(&tok, tok, init);
        } else if (!equal(tok, "}")) {
            Member *m = next_init_member(init->ty->members);
            if (m) {
                init->mem = m;
                initializer2(&tok, tok, member_child(init, m));
            }
        }
        while (consume(&tok, tok, ",")) {
            if (equal(tok, "}")) break;
            if (equal(tok, ".")) {
                designation(&tok, tok, init);
                continue;
            }
            warn_tok(tok, "excess elements in union initializer");
            skip_excess(&tok, tok);
        }
        *rest = skip(tok, "}");
        return;
    }
    Member *m = next_init_member(init->ty->members);
    if (m) {
        init->mem = m;
        initializer2(rest, tok, member_child(init, m));
    } else {
        *rest = tok;
    }
}

static void initializer2(Token **rest, Token *tok, Init *init) {
    init->tok = tok;
    Type *ty = init->ty;
    if (ty->kind == TY_ARRAY && is_string_for(tok, ty)) {
        string_initializer(rest, tok, init);
        return;
    }
    if (ty->kind == TY_ARRAY && equal(tok, "{") && is_string_for(tok->next, ty) &&
        (equal(tok->next->next, "}") || (equal(tok->next->next, ",") && equal(tok->next->next->next, "}")))) {
        /* char s[] = { "abc" } */
        string_initializer(&tok, tok->next, init);
        consume(&tok, tok, ",");
        *rest = skip(tok, "}");
        return;
    }
    if (ty->kind == TY_ARRAY) {
        if (equal(tok, "{")) array_init_braced(rest, tok, init);
        else array_init_unbraced(rest, tok, init);
        return;
    }
    if (ty->kind == TY_STRUCT) {
        if (equal(tok, "{")) {
            struct_init_braced(rest, tok, init);
            return;
        }
        /* an expression of struct type, or brace elision */
        Token *start = tok;
        Node *e = assign(&tok, tok);
        if (e->ty->kind == TY_STRUCT) {
            if (!type_compatible(e->ty, ty) && e->ty != ty)
                error_tok(start, "incompatible types when initializing type '%s' using type '%s'",
                          type_name(ty), type_name(e->ty));
            init->expr = e;
            *rest = tok;
            return;
        }
        struct_init_unbraced(rest, start, init);
        return;
    }
    if (ty->kind == TY_UNION) {
        if (!equal(tok, "{")) {
            Token *start = tok;
            Token *t2;
            Node *e = assign(&t2, tok);
            if (e->ty->kind == TY_UNION) {
                init->expr = e;
                *rest = t2;
                return;
            }
            tok = start;
        }
        union_init(rest, tok, init);
        return;
    }
    if (equal(tok, "{")) {
        /* a scalar in braces */
        tok = tok->next;
        if (equal(tok, "}")) {
            init->expr = new_num(0, ty_int, tok);
            *rest = tok->next;
            return;
        }
        initializer2(&tok, tok, init);
        while (consume(&tok, tok, ",")) {
            if (equal(tok, "}")) break;
            warn_tok(tok, "excess elements in scalar initializer");
            skip_excess(&tok, tok);
        }
        *rest = skip(tok, "}");
        return;
    }
    init->expr = assign(rest, tok);
}

/* Parse an initializer for type ty; *new_ty is ty with an unknown array length filled in. */
static Init *initializer(Token **rest, Token *tok, Type *ty, Type **new_ty) {
    Init *init = new_init(ty, 1);
    int saved = flex_max;
    flex_max = -1;
    initializer2(rest, tok, init);
    if (ty->kind == TY_ARRAY && ty->array_len < 0) {
        int len = flex_max + 1;
        Type *t = array_of(ty->base, len);
        /* rebuild the children with the final length */
        Init **c = aalloc(sizeof(Init *) * (len ? len : 1));
        for (int i = 0; i < len && i < init->nchildren; i++) c[i] = init->children[i];
        init->children = c;
        init->nchildren = len;
        init->is_flexible = 0;
        init->ty = t;
        *new_ty = t;
    } else if ((ty->kind == TY_STRUCT) && ty->is_flexible) {
        /* struct with a flexible array member initialized: grow the type */
        Member *last = ty->members;
        while (last && last->next) last = last->next;
        Init *fi = last ? init->children[last->idx] : NULL;
        if (fi && fi->nchildren > 0) {
            int n = 0;
            for (int i = 0; i < fi->nchildren; i++)
                if (fi->children[i]) n = i + 1;
            Type *t = copy_type(ty);
            t->origin = NULL;
            /* the members stay the same; only the object is bigger */
            t->size = (int)align_to(last->offset + n * last->ty->base->size, ty->align);
            Type *at = array_of(last->ty->base, n);
            fi->ty = at;
            fi->nchildren = n;
            init->ty = t;
            *new_ty = t;
        } else {
            *new_ty = ty;
        }
    } else {
        *new_ty = ty;
    }
    flex_max = saved;
    return init;
}

/* ---- local initializers: assignments ------------------------------------------------- */
typedef struct Desig Desig;
struct Desig {
    Desig *next;    /* toward the variable */
    int idx;
    Member *mem;
    Obj *var;
};

static Node *member_access(Node *base, Member *m, Token *tok) {
    Node *n = new_unary(ND_MEMBER, base, m->ty, tok);
    n->member = m;
    return n;
}

static Node *desig_lvalue(Desig *d, Token *tok) {
    if (d->var) return new_var_node(d->var, tok);
    if (d->mem) return member_access(desig_lvalue(d->next, tok), d->mem, tok);
    Node *base = desig_lvalue(d->next, tok);
    Node *p = new_add(base, new_num(d->idx, ty_long, tok), tok);
    return new_unary(ND_DEREF, p, p->ty->base, tok);
}

static Node *lvar_init_nodes(Init *init, Type *ty, Desig *d, Token *tok) {
    if (ty->kind == TY_ARRAY) {
        Node *n = new_node(ND_NULL_EXPR, tok);
        n->ty = ty_void;
        for (int i = 0; i < init->nchildren && i < ty->array_len; i++) {
            if (!init->children[i]) continue;
            Desig d2 = {d, i, NULL, NULL};
            Node *r = lvar_init_nodes(init->children[i], ty->base, &d2, tok);
            n = new_binary(ND_COMMA, n, r, ty_void, tok);
        }
        return n;
    }
    if ((ty->kind == TY_STRUCT || ty->kind == TY_UNION) && !init->expr) {
        Node *n = new_node(ND_NULL_EXPR, tok);
        n->ty = ty_void;
        for (Member *m = ty->members; m; m = m->next) {
            if (ty->kind == TY_UNION && init->mem != m) continue;
            Init *ci = m->idx < init->nchildren ? init->children[m->idx] : NULL;
            if (!ci) continue;
            Desig d2 = {d, 0, m, NULL};
            Node *r = lvar_init_nodes(ci, m->ty, &d2, tok);
            n = new_binary(ND_COMMA, n, r, ty_void, tok);
        }
        return n;
    }
    if (!init->expr) {
        Node *n = new_node(ND_NULL_EXPR, tok);
        n->ty = ty_void;
        return n;
    }
    Node *lhs = desig_lvalue(d, tok);
    return new_assign(lhs, init->expr, init->tok ? init->tok : tok);
}

static int64_t eval2(Node *n, char ***label, int *ok);
static double eval_double(Node *n, int *ok);
static Reloc *write_gvar_data(Reloc *cur, Init *init, Type *ty, char *buf, int offset, Member *bitfield);

/* Are all the values of an initializer constants (numbers, or addresses of statics)? */
static int init_is_constant(Init *init, Type *ty) {
    if (ty->kind == TY_ARRAY) {
        for (int i = 0; i < init->nchildren; i++)
            if (init->children[i] && !init_is_constant(init->children[i], ty->base)) return 0;
        return 1;
    }
    if ((ty->kind == TY_STRUCT || ty->kind == TY_UNION) && !init->expr) {
        for (Member *m = ty->members; m; m = m->next) {
            Init *ci = m->idx < init->nchildren ? init->children[m->idx] : NULL;
            if (ci && (ty->kind != TY_UNION || init->mem == m) && !init_is_constant(ci, m->ty)) return 0;
        }
        return 1;
    }
    if (!init->expr) return 1;
    if (!is_scalar(ty)) return 0;
    Node *e = rvalue(init->expr);
    int ok = 1;
    if (is_flonum(ty) || is_flonum(e->ty)) {
        if (ty->kind == TY_PTR) return 0;
        Node *c = new_cast(e, ty);
        eval_double(c->kind == ND_CAST ? c->lhs : c, &ok);
        return ok;
    }
    char **label = NULL;
    eval2(new_cast(e, ty), &label, &ok);
    if (label && ty->size != 8) return 0;
    return ok;
}

/* type of an initialized local: may complete an array size */
static Node *lvar_initializer(Token **rest, Token *tok, Obj *var) {
    Type *nt;
    Init *init = initializer(rest, tok, var->ty, &nt);
    const char *saved_what = assign_what;
    assign_what = "initialization of";
    var->ty = nt;
    if (var->align < nt->align) var->align = nt->align;
    Desig d = {NULL, 0, NULL, var};
    Node *zero = NULL;
    if (is_aggregate(nt) && !init->expr && nt->size >= 64 && init_is_constant(init, nt)) {
        /* a big constant initializer: copy it from an anonymous read-only object */
        Obj *src = new_anon_gvar(nt, tok);
        Reloc head = {0};
        char *buf = aalloc(nt->size);
        write_gvar_data(&head, init, nt, buf, 0, NULL);
        src->init_data = buf;
        src->rel = head.next;
        src->is_used = 1;
        assign_what = saved_what;
        return new_binary(ND_ASSIGN, new_var_node(var, tok), new_var_node(src, tok), nt, tok);
    }
    if (is_aggregate(nt) && !(init->expr)) {
        zero = new_node(ND_MEMZERO, tok);
        zero->var = var;
        zero->ty = ty_void;
    }
    Node *assigns = lvar_init_nodes(init, nt, &d, tok);
    assign_what = saved_what;
    if (zero) return new_binary(ND_COMMA, zero, assigns, ty_void, tok);
    return assigns;
}

/* ---- static initializers: bytes and relocations ----------------------------------------- */
static int64_t eval2(Node *n, char ***label, int *ok);
static double eval_double(Node *n, int *ok);

static void write_bytes(char *buf, int64_t v, int size) {
    for (int i = 0; i < size; i++) buf[i] = (char)(v >> (8 * i));
}

static int64_t read_bytes(char *buf, int size) {
    uint64_t v = 0;
    for (int i = 0; i < size; i++) v |= (uint64_t)(unsigned char)buf[i] << (8 * i);
    return (int64_t)v;
}

static Reloc *write_gvar_data(Reloc *cur, Init *init, Type *ty, char *buf, int offset, Member *bitfield) {
    if (ty->kind == TY_ARRAY) {
        int sz = ty->base->size;
        for (int i = 0; i < init->nchildren && i < (ty->array_len < 0 ? init->nchildren : ty->array_len); i++)
            if (init->children[i]) cur = write_gvar_data(cur, init->children[i], ty->base, buf, offset + sz * i, NULL);
        return cur;
    }
    if ((ty->kind == TY_STRUCT || ty->kind == TY_UNION) && !init->expr) {
        for (Member *m = ty->members; m; m = m->next) {
            if (ty->kind == TY_UNION && init->mem != m) continue;
            Init *ci = m->idx < init->nchildren ? init->children[m->idx] : NULL;
            if (!ci) continue;
            Type *mt = m->ty;
            if (mt->kind == TY_ARRAY && ci->ty->kind == TY_ARRAY && ci->ty->array_len > mt->array_len) mt = ci->ty;
            cur = write_gvar_data(cur, ci, mt, buf, offset + m->offset, m->is_bitfield ? m : NULL);
        }
        return cur;
    }
    if (!init->expr) return cur;
    Node *e = init->expr;
    Token *tok = init->tok ? init->tok : e->tok;
    if (ty->kind == TY_STRUCT || ty->kind == TY_UNION) {
        /* struct initialized from an expression: only a compound literal or a constant
         * object at file scope could work; we accept compound literals */
        Node *x = e;
        while (x->kind == ND_COMMA) x = x->rhs;
        if (x->kind == ND_VAR && x->var->init_data && !x->var->is_local) {
            memcpy(buf + offset, x->var->init_data, ty->size);
            for (Reloc *r = x->var->rel; r; r = r->next) {
                Reloc *n = aalloc(sizeof *n);
                *n = *r;
                n->offset += offset;
                cur = cur->next = n;
            }
            return cur;
        }
        error_tok(tok, "initializer element is not constant");
        return cur;
    }
    if (is_flonum(ty)) {
        int ok = 1;
        Node *c = new_cast(rvalue(e), ty);
        double d = eval_double(c->kind == ND_CAST ? c->lhs : c, &ok);
        if (!ok) {
            error_tok(tok, "initializer element is not constant");
            return cur;
        }
        if (ty->kind == TY_FLOAT) {
            float f = (float)d;
            memcpy(buf + offset, &f, 4);
        } else {
            memcpy(buf + offset, &d, 8);
        }
        return cur;
    }
    Node *c = new_cast(rvalue(e), ty);
    char **label = NULL;
    int ok = 1;
    int64_t v = eval2(c, &label, &ok);
    if (!ok) {
        error_tok(tok, "initializer element is not constant");
        return cur;
    }
    if (bitfield) {
        int usz = bitfield->ty->size;
        int64_t unit = read_bytes(buf + offset, usz);
        uint64_t mask = bitfield->bit_width == 64 ? ~0ull : ((1ull << bitfield->bit_width) - 1);
        unit = (int64_t)(((uint64_t)unit & ~(mask << bitfield->bit_offset)) |
                         (((uint64_t)v & mask) << bitfield->bit_offset));
        write_bytes(buf + offset, unit, usz);
        return cur;
    }
    if (label) {
        if (ty->size != 8) error_tok(tok, "initializer element is not computable at load time");
        Reloc *r = aalloc(sizeof *r);
        r->offset = offset;
        r->label = *label;
        r->addend = v;
        cur = cur->next = r;
        return cur;
    }
    write_bytes(buf + offset, v, ty->size);
    return cur;
}

static void gvar_initializer(Token **rest, Token *tok, Obj *var) {
    Type *nt;
    Init *init = initializer(rest, tok, var->ty, &nt);
    var->ty = nt;
    if (nt->size < 0) {
        error_tok(tok, "storage size of '%s' isn't known", var->name);
        return;
    }
    Reloc head = {0};
    char *buf = aalloc(nt->size ? nt->size : 1);
    write_gvar_data(&head, init, nt, buf, 0, NULL);
    var->init_data = buf;
    var->rel = head.next;
}

/* ---- constant expressions --------------------------------------------------------------- */
/* Evaluate an integer (or address) constant expression. `label`: when non-NULL the
 * result may be "address of *label + value". *ok becomes 0 if n is not constant. */
static int64_t eval_rval(Node *n, char ***label, int *ok);

static int64_t eval2(Node *n, char ***label, int *ok) {
    if (!*ok) return 0;
    if (is_flonum(n->ty)) {
        double d = eval_double(n, ok);
        return (int64_t)d;
    }
    int64_t l, r;
    Type *lt = n->lhs ? n->lhs->ty : NULL;
    switch (n->kind) {
    case ND_NUM:
        return n->val;
    case ND_ADD:
        l = eval2(n->lhs, label, ok);
        return wrap_int(l + eval2(n->rhs, NULL, ok), n->ty->kind == TY_PTR ? ty_long : n->ty);
    case ND_SUB:
        if (n->lhs->ty->kind == TY_PTR && n->rhs->ty->kind == TY_PTR) {
            char **l1 = NULL, **l2 = NULL;
            int64_t a = eval2(n->lhs, &l1, ok), b = eval2(n->rhs, &l2, ok);
            if (l1 || l2) {
                if (!l1 || !l2 || strcmp(*l1, *l2)) *ok = 0;
            }
            return a - b;
        }
        l = eval2(n->lhs, label, ok);
        return wrap_int(l - eval2(n->rhs, NULL, ok), n->ty->kind == TY_PTR ? ty_long : n->ty);
    case ND_MUL:
        l = eval2(n->lhs, NULL, ok);
        return wrap_int((int64_t)((uint64_t)l * (uint64_t)eval2(n->rhs, NULL, ok)), n->ty);
    case ND_DIV:
    case ND_MOD:
        l = eval2(n->lhs, NULL, ok);
        r = eval2(n->rhs, NULL, ok);
        if (!*ok) return 0;
        if (r == 0) {
            *ok = 0;
            return 0;
        }
        if (n->ty->is_unsigned) {
            uint64_t a = (uint64_t)l, b = (uint64_t)r;
            if (n->ty->size == 4) { a = (uint32_t)a; b = (uint32_t)b; }
            return wrap_int((int64_t)(n->kind == ND_DIV ? a / b : a % b), n->ty);
        }
        if (r == -1) return wrap_int(n->kind == ND_DIV ? (int64_t)(0 - (uint64_t)l) : 0, n->ty);
        return wrap_int(n->kind == ND_DIV ? l / r : l % r, n->ty);
    case ND_BITAND: l = eval2(n->lhs, NULL, ok); return wrap_int(l & eval2(n->rhs, NULL, ok), n->ty);
    case ND_BITOR: l = eval2(n->lhs, NULL, ok); return wrap_int(l | eval2(n->rhs, NULL, ok), n->ty);
    case ND_BITXOR: l = eval2(n->lhs, NULL, ok); return wrap_int(l ^ eval2(n->rhs, NULL, ok), n->ty);
    case ND_SHL:
        l = eval2(n->lhs, NULL, ok);
        r = eval2(n->rhs, NULL, ok);
        if ((uint64_t)r >= (uint64_t)n->ty->size * 8) return 0;
        return wrap_int((int64_t)((uint64_t)l << r), n->ty);
    case ND_SHR:
        l = eval2(n->lhs, NULL, ok);
        r = eval2(n->rhs, NULL, ok);
        if ((uint64_t)r >= (uint64_t)n->ty->size * 8) return n->ty->is_unsigned || l >= 0 ? 0 : -1;
        if (n->ty->is_unsigned) {
            uint64_t a = (uint64_t)l;
            if (n->ty->size == 4) a = (uint32_t)a;
            return wrap_int((int64_t)(a >> r), n->ty);
        }
        return wrap_int(l >> r, n->ty);
    case ND_EQ: case ND_NE: case ND_LT: case ND_LE: {
        if (is_flonum(lt)) {
            double a = eval_double(n->lhs, ok), b = eval_double(n->rhs, ok);
            switch (n->kind) {
            case ND_EQ: return a == b;
            case ND_NE: return a != b;
            case ND_LT: return a < b;
            default: return a <= b;
            }
        }
        l = eval2(n->lhs, NULL, ok);
        r = eval2(n->rhs, NULL, ok);
        int u = lt->is_unsigned || lt->kind == TY_PTR;
        switch (n->kind) {
        case ND_EQ: return l == r;
        case ND_NE: return l != r;
        case ND_LT: return u ? (uint64_t)l < (uint64_t)r : l < r;
        default: return u ? (uint64_t)l <= (uint64_t)r : l <= r;
        }
    }
    case ND_COND:
        return eval2(n->cond, NULL, ok) ? eval2(n->then, label, ok) : eval2(n->els, label, ok);
    case ND_COMMA:
        eval2(n->lhs, NULL, ok);
        return eval2(n->rhs, label, ok);
    case ND_NOT:
        return !eval2(n->lhs, NULL, ok);
    case ND_BITNOT:
        return wrap_int(~eval2(n->lhs, NULL, ok), n->ty);
    case ND_NEG:
        return wrap_int((int64_t)(0 - (uint64_t)eval2(n->lhs, NULL, ok)), n->ty);
    case ND_LOGAND:
        l = eval2(n->lhs, NULL, ok);
        return l && eval2(n->rhs, NULL, ok);
    case ND_LOGOR:
        l = eval2(n->lhs, NULL, ok);
        return l || eval2(n->rhs, NULL, ok);
    case ND_CAST: {
        Type *from = n->lhs->ty;
        if (is_flonum(from)) {
            double d = eval_double(n->lhs, ok);
            if (n->ty->kind == TY_BOOL) return d != 0;
            if (n->ty->is_unsigned && n->ty->size == 8) {
                if (d >= 9223372036854775808.0) return (int64_t)(uint64_t)d;
                return (int64_t)d;
            }
            return wrap_int((int64_t)d, n->ty);
        }
        int64_t v = eval2(n->lhs, label, ok);
        if (n->ty->kind == TY_BOOL) {
            if (label && *label) return 1;
            return v != 0;
        }
        if (is_integer(n->ty)) {
            if (label && *label && n->ty->size < 8) *ok = 0;
            return wrap_int(v, n->ty);
        }
        return v;
    }
    case ND_ADDR:
        return eval_rval(n->lhs, label, ok);
    case ND_LABEL_VAL:
        *ok = 0;
        return 0;
    case ND_BUILTIN: {
        if (n->builtin < BI_BSWAP16) {
            *ok = 0;
            return 0;
        }
        uint64_t v = (uint64_t)eval2(n->lhs, NULL, ok), r = 0;
        switch (n->builtin) {
        case BI_BSWAP16: return (int64_t)(uint16_t)((v >> 8) | (v << 8));
        case BI_BSWAP32:
        case BI_BSWAP64: {
            int nb = n->builtin == BI_BSWAP32 ? 4 : 8;
            for (int i = 0; i < nb; i++) r = (r << 8) | ((v >> (8 * i)) & 0xff);
            return (int64_t)r;
        }
        case BI_CLZ: case BI_CLZL: {
            int w = n->builtin == BI_CLZ ? 32 : 64, c = 0;
            if (!v) { *ok = 0; return 0; }
            while (!((v >> (w - 1 - c)) & 1)) c++;
            return c;
        }
        case BI_CTZ: case BI_CTZL: {
            int c = 0;
            if (!v) { *ok = 0; return 0; }
            while (!((v >> c) & 1)) c++;
            return c;
        }
        case BI_POPCOUNT: {
            int c = 0;
            for (; v; v &= v - 1) c++;
            return c;
        }
        }
        *ok = 0;
        return 0;
    }
    case ND_MEMBER:
    case ND_DEREF:
    case ND_VAR:
        /* arrays and functions are addresses */
        if (!label || (n->ty->kind != TY_ARRAY && n->ty->kind != TY_FUNC)) {
            *ok = 0;
            return 0;
        }
        return eval_rval(n, label, ok);
    default:
        *ok = 0;
        return 0;
    }
}

/* address of an lvalue at file scope */
static int64_t eval_rval(Node *n, char ***label, int *ok) {
    if (!*ok) return 0;
    switch (n->kind) {
    case ND_VAR:
        if (n->var->is_local || !label) {
            *ok = 0;
            return 0;
        }
        *label = &n->var->asm_name;
        n->var->is_referenced = 1;
        return 0;
    case ND_DEREF:
        return eval2(n->lhs, label, ok);
    case ND_MEMBER:
        return eval_rval(n->lhs, label, ok) + n->member->offset;
    case ND_COMMA:
        return eval_rval(n->rhs, label, ok);
    default:
        *ok = 0;
        return 0;
    }
}

static double eval_double(Node *n, int *ok) {
    if (!*ok) return 0;
    if (is_integer(n->ty)) {
        int64_t v = eval2(n, NULL, ok);
        if (n->ty->is_unsigned && n->ty->size == 8) return (double)(uint64_t)v;
        return (double)v;
    }
    double r;
    switch (n->kind) {
    case ND_NUM: return n->fval;
    case ND_ADD: r = eval_double(n->lhs, ok) + eval_double(n->rhs, ok); break;
    case ND_SUB: r = eval_double(n->lhs, ok) - eval_double(n->rhs, ok); break;
    case ND_MUL: r = eval_double(n->lhs, ok) * eval_double(n->rhs, ok); break;
    case ND_DIV: r = eval_double(n->lhs, ok) / eval_double(n->rhs, ok); break;
    case ND_NEG: r = -eval_double(n->lhs, ok); break;
    case ND_COND: return eval2(n->cond, NULL, ok) ? eval_double(n->then, ok) : eval_double(n->els, ok);
    case ND_COMMA: eval_double(n->lhs, ok); return eval_double(n->rhs, ok);
    case ND_CAST:
        if (is_flonum(n->lhs->ty)) r = eval_double(n->lhs, ok);
        else {
            int64_t v = eval2(n->lhs, NULL, ok);
            r = n->lhs->ty->is_unsigned && n->lhs->ty->size == 8 ? (double)(uint64_t)v : (double)v;
        }
        break;
    default:
        *ok = 0;
        return 0;
    }
    if (n->ty->kind == TY_FLOAT) r = (float)r;
    return r;
}

int64_t const_expr_value(Node *n, int *ok) {
    *ok = 1;
    return eval2(n, NULL, ok);
}

static int64_t const_expr(Token **rest, Token *tok) {
    Node *n = conditional(rest, tok);
    if (!is_integer(n->ty)) {
        error_tok(tok, "integer constant expression expected");
        return 0;
    }
    int ok = 1;
    int64_t v = eval2(n, NULL, &ok);
    if (!ok) {
        error_tok(tok, "expression is not an integer constant expression");
        return 0;
    }
    return v;
}

/* ---- declarations ------------------------------------------------------------------------ */
static void declare_global(Token *name, Type *ty, VarAttr *attr, Obj **out);

static Node *declaration(Token **rest, Token *tok, Type *base, VarAttr *attr) {
    Node head = {0}, *cur = &head;
    int i = 0;
    while (!equal(tok, ";")) {
        if (i++ > 0) {
            if (!equal(tok, ",")) {
                if (tok->bol || equal(tok, "}")) {
                    error_tok(tok, "expected ',' or ';' before '%.*s'", tok->len, tok->loc);
                    *rest = tok;
                    Node *blk = new_node(ND_BLOCK, tok);
                    blk->body = head.next;
                    return blk;
                }
                syntax_error(tok, "expected ',' or ';' before '%.*s'", tok->len, tok->loc);
            }
            tok = tok->next;
        }
        Token *name = NULL;
        memset(&declarator_attr, 0, sizeof declarator_attr);
        Type *ty = declarator(&tok, tok, base, &name);
        VarAttr a2 = *attr;
        if (declarator_attr.align > a2.align) a2.align = declarator_attr.align;
        tok = skip_attributes(tok, &a2, NULL);
        if (!name) {
            error_tok(tok, "expected an identifier in declaration");
            continue;
        }
        if (attr->is_typedef) {
            Binding *b = find_ident(name);
            if (b && b->depth == scope_depth && !(b->kind == B_TYPEDEF && type_compatible(b->ty, ty)))
                error_tok(name, "redefinition of '%.*s'", name->len, name->loc);
            b = bind_ident(name, B_TYPEDEF);
            b->ty = ty;
            if (equal(tok, "=")) syntax_error(tok, "typedef '%.*s' is initialized", name->len, name->loc);
            continue;
        }
        if (ty->kind == TY_VOID) {
            error_tok(name, "variable '%.*s' declared void", name->len, name->loc);
            ty = ty_int;
        }
        if (ty->kind == TY_FUNC || attr->is_extern) {
            /* a block-scope function declaration or extern: refers to file scope */
            Obj *g;
            declare_global(name, ty, &a2, &g);
            Binding *b = bind_ident(name, B_VAR);
            b->var = g;
            if (equal(tok, "=")) {
                error_tok(tok, "'%.*s' has both 'extern' and initializer", name->len, name->loc);
                assign(&tok, tok->next);
            }
            continue;
        }
        if (attr->is_static) {
            /* static local: a global object with a unique assembler name */
            Binding *prev = find_ident(name);
            if (prev && prev->depth == scope_depth) error_tok(name, "redeclaration of '%.*s'", name->len, name->loc);
            Obj *v = new_gvar(tok_str(name), ty, name);
            v->asm_name = aformat("%s.%d", v->name, unique_id++);
            v->is_static = 1;
            v->is_definition = 1;
            if (a2.align > v->align) v->align = a2.align;
            Binding *b = bind_ident(name, B_VAR);
            b->var = v;
            if (equal(tok, "=")) gvar_initializer(&tok, tok->next, v);
            if (v->ty->size < 0) error_tok(name, "storage size of '%.*s' isn't known", name->len, name->loc);
            continue;
        }
        Binding *prev = find_ident(name);
        if (prev && prev->depth == scope_depth)
            error_tok(name, "redeclaration of '%.*s'", name->len, name->loc);
        Obj *var = new_lvar(tok_str(name), ty, name);
        if (a2.align > var->align) var->align = a2.align;
        Binding *b = bind_ident(name, B_VAR);
        b->var = var;
        if (equal(tok, "=")) {
            Node *init = lvar_initializer(&tok, tok->next, var);
            cur = cur->next = new_unary(ND_EXPR_STMT, init, ty_void, name);
        }
        if (var->ty->kind == TY_ARRAY && var->ty->size < 0)
            error_tok(name, "array size missing in '%.*s'", name->len, name->loc);
        else if (var->ty->size < 0)
            error_tok(name, "storage size of '%.*s' isn't known", name->len, name->loc);
        if (var->ty->size > 64 * 1024 * 1024)
            error_tok(name, "local variable '%.*s' is too large for the stack", name->len, name->loc);
    }
    *rest = tok->next;
    Node *blk = new_node(ND_BLOCK, tok);
    blk->body = head.next;
    return blk;
}

/* Declare a file-scope name, merging with earlier declarations. */
static void declare_global(Token *name, Type *ty, VarAttr *attr, Obj **out) {
    char *s = tok_str(name);
    Obj *prev = hm_get(&global_names, s, (int)strlen(s));
    if (prev) {
        if (!type_compatible(prev->ty, ty)) {
            /* allow int f(); vs prototype; arrays with and without size */
            if (!(prev->ty->kind == TY_ARRAY && ty->kind == TY_ARRAY && type_compatible(prev->ty->base, ty->base)))
                error_tok(name, "conflicting types for '%s'", s);
        }
        if (ty->kind == TY_ARRAY && ty->size >= 0 && prev->ty->size < 0) prev->ty = ty;
        if (ty->kind == TY_FUNC && !ty->is_oldstyle && prev->ty->is_oldstyle) prev->ty = ty;
        if (attr->is_static && !prev->is_static && prev->is_definition)
            error_tok(name, "static declaration of '%s' follows non-static declaration", s);
        if (attr->is_static) prev->is_static = 1;
        if (attr->is_inline) prev->is_inline = 1;
        if (attr->align > prev->align) prev->align = attr->align;
        *out = prev;
        return;
    }
    Obj *v = new_gvar(s, ty, name);
    v->is_function = ty->kind == TY_FUNC;
    v->is_static = attr->is_static;
    v->is_extern = attr->is_extern;
    v->is_inline = attr->is_inline;
    if (attr->align > v->align) v->align = attr->align;
    hm_put(&global_names, v->name, (int)strlen(v->name), v);
    *out = v;
}

/* ---- statements -------------------------------------------------------------------------- */
/* An expression whose value is not used: x++ and x-- need no temporary for the old value. */
static Node *discard_value(Node *e) {
    if (e->kind == ND_COMMA && e->case_hi == 1 && e->init) {
        Token *t = e->tok;
        return compound_assign(e->val > 0 ? ND_ADD : ND_SUB, e->init, new_num(1, ty_int, t), t);
    }
    if (e->kind == ND_COMMA) e->rhs = discard_value(e->rhs);
    return e;
}

static Node *expr_stmt(Token **rest, Token *tok) {
    Node *n = new_node(ND_EXPR_STMT, tok);
    n->lhs = discard_value(expr(&tok, tok));
    n->ty = ty_void;
    *rest = expect_semi(tok);
    return n;
}

static Node *to_bool(Node *n) {
    n = rvalue(n);
    if (!is_scalar(n->ty)) {
        error_tok(n->tok, "used %s type value where scalar is required", type_name(n->ty));
        return new_num(0, ty_int, n->tok);
    }
    return n;
}

static void warn_assign_in_cond(Node *c) {
    if (opt_wall && c->kind == ND_ASSIGN && c->tok && equal(c->tok, "="))
        warn_tok(c->tok, "suggest parentheses around assignment used as truth value");
}

static Node *cond_expr(Token **rest, Token *tok) {
    tok = skip(tok, "(");
    Node *c = expr(&tok, tok);
    warn_assign_in_cond(c);
    *rest = skip(tok, ")");
    return to_bool(c);
}

static Node *stmt2(Token **rest, Token *tok);

static Node *stmt(Token **rest, Token *tok) {
    if (++stmt_depth > MAX_NEST) {
        error_tok(tok, "statements nested too deeply (more than %d levels)", MAX_NEST);
        fprintf(stderr, "compilation terminated.\n");
        exit(1);
    }
    Node *n = stmt2(rest, tok);
    stmt_depth--;
    return n;
}

static Node *stmt2(Token **rest, Token *tok) {
    if (equal(tok, "return")) {
        Node *n = new_node(ND_RETURN, tok);
        Type *rt = cur_fn->ty->base;
        if (consume(rest, tok->next, ";")) {
            if (rt->kind != TY_VOID) warn_tok(tok, "'return' with no value, in function returning non-void");
            return n;
        }
        Node *e = expr(&tok, tok->next);
        *rest = expect_semi(tok);
        if (rt->kind == TY_VOID) {
            if (e->ty->kind != TY_VOID) warn_tok(n->tok, "'return' with a value, in function returning void");
            n->lhs = new_cast(rvalue(e), ty_void);
            return n;
        }
        if (rt->kind == TY_STRUCT || rt->kind == TY_UNION) {
            if (!type_compatible(rt, e->ty)) error_tok(e->tok, "incompatible types when returning type '%s' but '%s' was expected", type_name(e->ty), type_name(rt));
            n->lhs = e;
        } else {
            Node *a = rvalue(e);
            if (rt->kind == TY_PTR && is_integer(a->ty) && !is_null_constant(a))
                warn_tok(e->tok, "returning '%s' from a function with return type '%s' makes pointer from integer without a cast", type_name(a->ty), type_name(rt));
            else if (is_integer(rt) && a->ty->kind == TY_PTR)
                warn_tok(e->tok, "returning '%s' from a function with return type '%s' makes integer from pointer without a cast", type_name(a->ty), type_name(rt));
            else if (!is_scalar(a->ty))
                error_tok(e->tok, "incompatible types when returning type '%s' but '%s' was expected", type_name(a->ty), type_name(rt));
            n->lhs = new_cast(a, rt);
        }
        return n;
    }
    if (equal(tok, "if")) {
        /* if ... else if ... else if ...: a loop, so long chains do not nest */
        Node *first = NULL, *last = NULL;
        for (;;) {
            Node *n = new_node(ND_IF, tok);
            n->cond = cond_expr(&tok, tok->next);
            n->then = stmt(&tok, tok);
            if (last) last->els = n;
            else first = n;
            last = n;
            if (equal(tok, "else") && equal(tok->next, "if")) {
                tok = tok->next;
                continue;
            }
            if (equal(tok, "else")) n->els = stmt(&tok, tok->next);
            break;
        }
        *rest = tok;
        return first;
    }
    if (equal(tok, "switch")) {
        Node *n = new_node(ND_SWITCH, tok);
        tok = skip(tok->next, "(");
        Node *c = expr(&tok, tok);
        tok = skip(tok, ")");
        c = rvalue(c);
        if (!is_integer(c->ty)) {
            error_tok(c->tok, "switch quantity not an integer");
            c = new_num(0, ty_int, c->tok);
        }
        n->cond = promote(c);
        Node *sw = cur_switch;
        cur_switch = n;
        char *brk = brk_label;
        brk_label = n->brk_label = new_unique("brk");
        n->then = stmt(rest, tok);
        cur_switch = sw;
        brk_label = brk;
        return n;
    }
    if (equal(tok, "case")) {
        if (!cur_switch) error_tok(tok, "case label not within a switch statement");
        Node *n = new_node(ND_CASE, tok);
        int64_t lo = const_expr(&tok, tok->next), hi = lo;
        if (equal(tok, "...")) hi = const_expr(&tok, tok->next);
        tok = skip(tok, ":");
        n->label = new_unique("case");
        if (cur_switch) {
            Type *ct = cur_switch->cond->ty;
            lo = wrap_int(lo, ct);
            hi = wrap_int(hi, ct);
            for (Node *c = cur_switch->case_next; c; c = c->case_next) {
                int overlap = ct->is_unsigned ? !((uint64_t)hi < (uint64_t)c->case_lo || (uint64_t)lo > (uint64_t)c->case_hi)
                                              : !(hi < c->case_lo || lo > c->case_hi);
                if (overlap) {
                    error_tok(n->tok, "duplicate case value");
                    break;
                }
            }
            n->case_lo = lo;
            n->case_hi = hi;
            n->case_next = cur_switch->case_next;
            cur_switch->case_next = n;
        }
        if (equal(tok, "}")) {
            warn_tok(tok, "label at end of compound statement");
            *rest = tok;
            n->lhs = new_node(ND_BLOCK, tok);
            return n;
        }
        n->lhs = stmt(rest, tok);
        return n;
    }
    if (equal(tok, "default")) {
        if (!cur_switch) error_tok(tok, "'default' label not within a switch statement");
        Node *n = new_node(ND_CASE, tok);
        tok = skip(tok->next, ":");
        n->label = new_unique("default");
        if (cur_switch) {
            if (cur_switch->default_case) error_tok(n->tok, "multiple default labels in one switch");
            cur_switch->default_case = n;
        }
        if (equal(tok, "}")) {
            *rest = tok;
            n->lhs = new_node(ND_BLOCK, tok);
            return n;
        }
        n->lhs = stmt(rest, tok);
        return n;
    }
    if (equal(tok, "for")) {
        Node *n = new_node(ND_FOR, tok);
        tok = skip(tok->next, "(");
        enter_scope();
        char *brk = brk_label, *cont = cont_label;
        brk_label = n->brk_label = new_unique("brk");
        cont_label = n->cont_label = new_unique("cont");
        if (is_typename(tok)) {
            VarAttr attr = {0};
            Type *base = declspec(&tok, tok, &attr);
            n->init = declaration(&tok, tok, base, &attr);
        } else if (!equal(tok, ";")) {
            n->init = expr_stmt(&tok, tok);
        } else {
            tok = tok->next;
        }
        if (!equal(tok, ";")) {
            Node *c = expr(&tok, tok);
            warn_assign_in_cond(c);
            n->cond = to_bool(c);
        }
        tok = skip(tok, ";");
        if (!equal(tok, ")")) n->inc = discard_value(expr(&tok, tok));
        tok = skip(tok, ")");
        n->then = stmt(rest, tok);
        leave_scope();
        brk_label = brk;
        cont_label = cont;
        return n;
    }
    if (equal(tok, "while")) {
        Node *n = new_node(ND_FOR, tok);
        n->cond = cond_expr(&tok, tok->next);
        char *brk = brk_label, *cont = cont_label;
        brk_label = n->brk_label = new_unique("brk");
        cont_label = n->cont_label = new_unique("cont");
        n->then = stmt(rest, tok);
        brk_label = brk;
        cont_label = cont;
        return n;
    }
    if (equal(tok, "do")) {
        Node *n = new_node(ND_DO, tok);
        char *brk = brk_label, *cont = cont_label;
        brk_label = n->brk_label = new_unique("brk");
        cont_label = n->cont_label = new_unique("cont");
        n->then = stmt(&tok, tok->next);
        brk_label = brk;
        cont_label = cont;
        tok = skip(tok, "while");
        n->cond = cond_expr(&tok, tok);
        *rest = skip(tok, ";");
        return n;
    }
    if (equal(tok, "goto")) {
        if (equal(tok->next, "*")) {
            Node *n = new_node(ND_GOTO_EXPR, tok);
            n->lhs = rvalue(expr(&tok, tok->next->next));
            *rest = skip(tok, ";");
            return n;
        }
        Node *n = new_node(ND_GOTO, tok);
        n->label = get_ident(tok->next);
        n->tok = tok->next;
        n->goto_next = cur_gotos;
        cur_gotos = n;
        *rest = skip(tok->next->next, ";");
        return n;
    }
    if (equal(tok, "break")) {
        if (!brk_label) error_tok(tok, "break statement not within loop or switch");
        Node *n = new_node(ND_BREAK, tok);
        n->unique_label = brk_label;
        *rest = expect_semi(tok->next);
        return n;
    }
    if (equal(tok, "continue")) {
        if (!cont_label) error_tok(tok, "continue statement not within a loop");
        Node *n = new_node(ND_CONTINUE, tok);
        n->unique_label = cont_label;
        *rest = expect_semi(tok->next);
        return n;
    }
    if (equal(tok, "asm") || equal(tok, "__asm__") || equal(tok, "__asm")) {
        error_tok(tok, "inline assembly is not supported by this compiler");
        while (!equal(tok, ";") && tok->kind != TK_EOF) tok = tok->next;
        *rest = skip(tok, ";");
        return new_node(ND_BLOCK, tok);
    }
    if (tok->kind == TK_IDENT && equal(tok->next, ":")) {
        Node *n = new_node(ND_LABEL, tok);
        n->label = tok_str(tok);
        n->unique_label = new_unique("label");
        for (Node *l = cur_labels; l; l = l->goto_next)
            if (!strcmp(l->label, n->label)) error_tok(tok, "duplicate label '%s'", n->label);
        n->goto_next = cur_labels;
        cur_labels = n;
        tok = skip_attributes(tok->next->next, NULL, NULL);
        if (equal(tok, "}")) {
            *rest = tok;
            n->lhs = new_node(ND_BLOCK, tok);
            return n;
        }
        n->lhs = stmt(rest, tok);
        return n;
    }
    if (equal(tok, "{")) return compound_stmt(rest, tok->next);
    if (equal(tok, ";")) {
        *rest = tok->next;
        return new_node(ND_BLOCK, tok);
    }
    return expr_stmt(rest, tok);
}

/* Skip tokens after a syntax error to a statement boundary. */
static Token *sync_stmt(Token *tok) {
    int depth = 0;
    while (tok->kind != TK_EOF) {
        if (equal(tok, "{")) depth++;
        else if (equal(tok, "}")) {
            if (depth == 0) return tok;
            if (--depth == 0) return tok->next;
        } else if (equal(tok, ";") && depth == 0) {
            return tok->next;
        }
        tok = tok->next;
    }
    return tok;
}

static void check_unused(Scope *s) {
    if (!opt_wall) return;
    for (Binding *b = s->idents; b; b = b->scope_next)
        if (b->kind == B_VAR && b->var && b->var->is_local && !b->var->is_used && !b->var->is_param && b->var->tok)
            warn_tok(b->var->tok, "unused variable '%s'", b->var->name);
}

/* One declaration or statement of a block, appended to *cur. */
static void block_item(Token **rest, Token *tok, Node **cur) {
    if (is_typename(tok) && !equal(tok->next, ":")) {
        VarAttr attr = {0};
        Type *base = declspec(&tok, tok, &attr);
        if (equal(tok, ";")) {
            *rest = tok->next;
            return;
        }
        *cur = (*cur)->next = declaration(rest, tok, base, &attr);
        return;
    }
    if (equal(tok, "_Static_assert")) {
        Token *t = tok;
        tok = skip(tok->next, "(");
        int64_t v = const_expr(&tok, tok);
        if (consume(&tok, tok, ",")) tok = tok->next;
        tok = skip(tok, ")");
        *rest = skip(tok, ";");
        if (!v) error_tok(t, "static assertion failed");
        return;
    }
    *cur = (*cur)->next = stmt(rest, tok);
}

/* Run block_item with a recovery point; returns 1 after a syntax error. */
static int try_block_item(Token **rest, Token *tok, Node **cur) {
    jmp_buf jb;
    jmp_buf *saved = recover_point;
    recover_point = &jb;
    if (setjmp(jb)) {
        recover_point = saved;
        return 1;
    }
    block_item(rest, tok, cur);
    recover_point = saved;
    return 0;
}

static Node *compound_stmt(Token **rest, Token *tok) {
    Node *n = new_node(ND_BLOCK, tok);
    Node head = {0}, *cur = &head;
    enter_scope();
    Scope *my_scope = scope;
    int my_depth = scope_depth;
    while (!equal(tok, "}")) {
        if (tok->kind == TK_EOF) {
            error_tok(tok, "expected '}' at end of input");
            break;
        }
        char *sb = brk_label, *sc = cont_label;
        Node *ssw = cur_switch;
        int sed = expr_depth, ssd = stmt_depth;
        if (try_block_item(&tok, tok, &cur)) {
            expr_depth = sed;
            stmt_depth = ssd;
            while (scope_depth > my_depth) leave_scope();
            scope = my_scope;
            brk_label = sb;
            cont_label = sc;
            cur_switch = ssw;
            tok = sync_stmt(error_token);
        }
    }
    check_unused(scope);
    leave_scope();
    n->body = head.next;
    *rest = tok->kind == TK_EOF ? tok : tok->next;
    return n;
}

/* ---- expressions -------------------------------------------------------------------------- */
static Node *expr(Token **rest, Token *tok) {
    Node *n = assign(&tok, tok);
    while (equal(tok, ",")) {
        Token *op = tok;
        Node *r = assign(&tok, tok->next);
        r = rvalue(r);
        n = new_binary(ND_COMMA, n, r, r->ty, op);
    }
    *rest = tok;
    return n;
}

static void check_assignable(Node *l, Token *tok) {
    if (!is_lvalue(l)) error_tok(tok, "lvalue required as left operand of assignment");
    else if (l->ty->kind == TY_ARRAY) error_tok(tok, "assignment to expression with array type");
    else if (l->ty->kind == TY_FUNC) error_tok(tok, "lvalue required as left operand of assignment");
}

/* Conversion "as if by assignment" (C11 6.5.16.1), with gcc-style warnings. */
static Node *assign_convert(Node *r, Type *ty, Token *tok, const char *what) {
    r = rvalue(r);
    if (ty->kind == TY_STRUCT || ty->kind == TY_UNION) {
        if (r->ty != ty && !type_compatible(r->ty, ty))
            error_tok(tok, "incompatible types when %s type '%s' using type '%s'", what, type_name(ty), type_name(r->ty));
        return r;
    }
    if (r->ty->kind == TY_STRUCT || r->ty->kind == TY_UNION || r->ty->kind == TY_VOID) {
        error_tok(tok, "incompatible types when %s type '%s' using type '%s'", what, type_name(ty), type_name(r->ty));
        return new_num(0, ty, tok);
    }
    if (ty->kind == TY_PTR) {
        if (is_integer(r->ty) && !is_null_constant(r))
            warn_tok(tok, "%s '%s' from '%s' makes pointer from integer without a cast", what, type_name(ty), type_name(r->ty));
        else if (is_flonum(r->ty)) {
            error_tok(tok, "incompatible types when %s type '%s' using type '%s'", what, type_name(ty), type_name(r->ty));
            return new_num(0, ty, tok);
        } else if (r->ty->kind == TY_PTR && ty->base->kind != TY_VOID && r->ty->base->kind != TY_VOID &&
                   !type_compatible(ty->base, r->ty->base)) {
            int both_char = is_integer(ty->base) && is_integer(r->ty->base) && ty->base->size == r->ty->base->size;
            if (both_char)
                warn_tok(tok, "pointer targets in %s '%s' from '%s' differ in signedness", what, type_name(ty), type_name(r->ty));
            else
                warn_tok(tok, "%s '%s' from incompatible pointer type '%s'", what, type_name(ty), type_name(r->ty));
        }
    } else if (is_integer(ty) && r->ty->kind == TY_PTR && ty->kind != TY_BOOL) {
        warn_tok(tok, "%s '%s' from '%s' makes integer from pointer without a cast", what, type_name(ty), type_name(r->ty));
    }
    return new_cast(r, ty);
}

static const char *assign_what = "assignment to";   /* or "initialization of" */

static Node *new_assign(Node *l, Node *r, Token *tok) {
    check_assignable(l, tok);
    r = assign_convert(r, l->ty, tok, assign_what);
    return new_binary(ND_ASSIGN, l, r, l->ty, tok);
}

/* Make an lvalue that can be evaluated several times without repeating side effects:
 * returns the replacement lvalue and appends the set-up assignment to *setup. */
static Node *stable_lvalue(Node *lv, Node **setup, Token *tok) {
    if (lv->kind == ND_VAR) return lv;
    if (is_bitfield(lv)) {
        Node *base = stable_lvalue(lv->lhs, setup, tok);
        return member_access(base, lv->member, tok);
    }
    Type *pty = pointer_to(lv->ty);
    Obj *tmp = new_temp(pty, tok);
    Node *addr = new_unary(ND_ADDR, lv, pty, tok);
    Node *set = new_binary(ND_ASSIGN, new_var_node(tmp, tok), addr, pty, tok);
    *setup = *setup ? new_binary(ND_COMMA, *setup, set, pty, tok) : set;
    return new_unary(ND_DEREF, new_var_node(tmp, tok), lv->ty, tok);
}

/* a op= b  ->  (tmp = &a, *tmp = *tmp op b) */
static Node *compound_assign(NodeKind op, Node *l, Node *r, Token *tok) {
    check_assignable(l, tok);
    if (!cur_fn) {
        error_tok(tok, "initializer element is not constant");
        return l;
    }
    Node *setup = NULL;
    Node *lv = stable_lvalue(l, &setup, tok);
    Node *val;
    if (op == ND_ADD) val = new_add(lv, r, tok);
    else if (op == ND_SUB) val = new_sub(lv, r, tok);
    else val = binary_op(op, lv, r, tok);
    Node *lv2 = lv;
    Node *a = new_binary(ND_ASSIGN, lv2, assign_convert(val, l->ty, tok, "assignment to"), l->ty, tok);
    if (setup) return new_binary(ND_COMMA, setup, a, l->ty, tok);
    return a;
}

/* a++ -> (tmp = &a, old = *tmp, *tmp = old + 1, old) */
static Node *post_incdec(Node *l, int delta, Token *tok) {
    check_assignable(l, tok);
    if (!is_scalar(l->ty)) {
        error_tok(tok, "wrong type argument to %s", delta > 0 ? "increment" : "decrement");
        return l;
    }
    if (!cur_fn) {
        error_tok(tok, "initializer element is not constant");
        return l;
    }
    Node *setup = NULL;
    Node *lv = stable_lvalue(l, &setup, tok);
    Type *vt = is_bitfield(l) ? promoted_type(l) : l->ty;
    Obj *old = new_temp(vt, tok);
    Node *save = new_binary(ND_ASSIGN, new_var_node(old, tok), new_cast(lv, vt), vt, tok);
    Node *one = new_num(1, ty_int, tok);
    Node *v = delta > 0 ? new_add(new_var_node(old, tok), one, tok) : new_sub(new_var_node(old, tok), one, tok);
    Node *upd = new_binary(ND_ASSIGN, lv, assign_convert(v, l->ty, tok, "assignment to"), l->ty, tok);
    Node *n = new_binary(ND_COMMA, save, upd, l->ty, tok);
    n = new_binary(ND_COMMA, n, new_var_node(old, tok), vt, tok);
    if (setup) n = new_binary(ND_COMMA, setup, n, vt, tok);
    /* remembered so that "x++;" (value unused) can become "x += 1" */
    n->init = l;
    n->val = delta;
    n->case_hi = 1;
    return n;
}

static Node *assign(Token **rest, Token *tok) {
    Node *n = conditional(&tok, tok);
    static const struct { const char *op; NodeKind kind; } ops[] = {
        {"+=", ND_ADD}, {"-=", ND_SUB}, {"*=", ND_MUL}, {"/=", ND_DIV}, {"%=", ND_MOD},
        {"&=", ND_BITAND}, {"|=", ND_BITOR}, {"^=", ND_BITXOR}, {"<<=", ND_SHL}, {">>=", ND_SHR},
    };
    if (equal(tok, "=")) {
        Token *op = tok;
        Node *r = assign(rest, tok->next);
        return new_assign(n, r, op);
    }
    for (size_t i = 0; i < sizeof ops / sizeof *ops; i++) {
        if (equal(tok, ops[i].op)) {
            Token *op = tok;
            Node *r = assign(rest, tok->next);
            return compound_assign(ops[i].kind, n, r, op);
        }
    }
    *rest = tok;
    return n;
}

static Node *conditional(Token **rest, Token *tok) {
    Node *c = logor(&tok, tok);
    if (!equal(tok, "?")) {
        *rest = tok;
        return c;
    }
    Token *q = tok;
    Node *n = new_node(ND_COND, q);
    n->cond = to_bool(c);
    Node *a;
    if (equal(tok->next, ":")) {
        /* gcc's a ?: b */
        error_tok(tok, "the 'a ?: b' extension is not supported");
        a = c;
        tok = tok->next->next;
    } else {
        a = expr(&tok, tok->next);
        tok = skip(tok, ":");
    }
    Node *b = conditional(rest, tok);
    a = rvalue(a);
    b = rvalue(b);
    Type *ta = a->ty, *tb = b->ty;
    Type *rt;
    if (is_numeric(ta) && is_numeric(tb)) {
        rt = common_type(promoted_type(a), promoted_type(b));
        a = new_cast(promote(a), rt);
        b = new_cast(promote(b), rt);
    } else if (ta->kind == TY_VOID || tb->kind == TY_VOID) {
        rt = ty_void;
    } else if (ta->kind == TY_PTR && tb->kind == TY_PTR) {
        if (ta->base->kind == TY_VOID) rt = ta;
        else if (tb->base->kind == TY_VOID) rt = tb;
        else {
            if (!type_compatible(ta->base, tb->base)) warn_tok(q, "pointer type mismatch in conditional expression");
            rt = ta;
        }
    } else if (ta->kind == TY_PTR && is_integer(tb)) {
        if (!is_null_constant(b)) warn_tok(q, "pointer/integer type mismatch in conditional expression");
        rt = ta;
        b = new_cast(b, rt);
    } else if (tb->kind == TY_PTR && is_integer(ta)) {
        if (!is_null_constant(a)) warn_tok(q, "pointer/integer type mismatch in conditional expression");
        rt = tb;
        a = new_cast(a, rt);
    } else if ((ta->kind == TY_STRUCT || ta->kind == TY_UNION) && type_compatible(ta, tb)) {
        rt = ta;
    } else {
        error_tok(q, "type mismatch in conditional expression");
        rt = ta;
    }
    n->then = a;
    n->els = b;
    n->ty = rt;
    return n;
}

static Node *binary_op(NodeKind kind, Node *l, Node *r, Token *tok);

static Node *logand(Token **rest, Token *tok);
static Node *bitor_(Token **rest, Token *tok);
static Node *bitxor_(Token **rest, Token *tok);
static Node *bitand_(Token **rest, Token *tok);
static Node *equality(Token **rest, Token *tok);
static Node *relational(Token **rest, Token *tok);
static Node *shift(Token **rest, Token *tok);
static Node *additive(Token **rest, Token *tok);
static Node *multiplicative(Token **rest, Token *tok);

static Node *logor(Token **rest, Token *tok) {
    Node *n = logand(&tok, tok);
    while (equal(tok, "||")) {
        Token *op = tok;
        Node *r = logand(&tok, tok->next);
        n = new_binary(ND_LOGOR, to_bool(n), to_bool(r), ty_int, op);
    }
    *rest = tok;
    return n;
}

static Node *logand(Token **rest, Token *tok) {
    Node *n = bitor_(&tok, tok);
    while (equal(tok, "&&")) {
        Token *op = tok;
        Node *r = bitor_(&tok, tok->next);
        n = new_binary(ND_LOGAND, to_bool(n), to_bool(r), ty_int, op);
    }
    *rest = tok;
    return n;
}

static Node *bitor_(Token **rest, Token *tok) {
    Node *n = bitxor_(&tok, tok);
    while (equal(tok, "|")) {
        Token *op = tok;
        n = binary_op(ND_BITOR, n, bitxor_(&tok, tok->next), op);
    }
    *rest = tok;
    return n;
}

static Node *bitxor_(Token **rest, Token *tok) {
    Node *n = bitand_(&tok, tok);
    while (equal(tok, "^")) {
        Token *op = tok;
        n = binary_op(ND_BITXOR, n, bitand_(&tok, tok->next), op);
    }
    *rest = tok;
    return n;
}

static Node *bitand_(Token **rest, Token *tok) {
    Node *n = equality(&tok, tok);
    while (equal(tok, "&")) {
        Token *op = tok;
        n = binary_op(ND_BITAND, n, equality(&tok, tok->next), op);
    }
    *rest = tok;
    return n;
}

static Node *equality(Token **rest, Token *tok) {
    Node *n = relational(&tok, tok);
    for (;;) {
        Token *op = tok;
        if (equal(tok, "==")) n = binary_op(ND_EQ, n, relational(&tok, tok->next), op);
        else if (equal(tok, "!=")) n = binary_op(ND_NE, n, relational(&tok, tok->next), op);
        else break;
    }
    *rest = tok;
    return n;
}

static Node *relational(Token **rest, Token *tok) {
    Node *n = shift(&tok, tok);
    for (;;) {
        Token *op = tok;
        if (equal(tok, "<")) n = binary_op(ND_LT, n, shift(&tok, tok->next), op);
        else if (equal(tok, "<=")) n = binary_op(ND_LE, n, shift(&tok, tok->next), op);
        else if (equal(tok, ">")) n = binary_op(ND_LT, shift(&tok, tok->next), n, op);
        else if (equal(tok, ">=")) n = binary_op(ND_LE, shift(&tok, tok->next), n, op);
        else break;
    }
    *rest = tok;
    return n;
}

static Node *shift(Token **rest, Token *tok) {
    Node *n = additive(&tok, tok);
    for (;;) {
        Token *op = tok;
        if (equal(tok, "<<")) n = binary_op(ND_SHL, n, additive(&tok, tok->next), op);
        else if (equal(tok, ">>")) n = binary_op(ND_SHR, n, additive(&tok, tok->next), op);
        else break;
    }
    *rest = tok;
    return n;
}

static Node *pointer_scale(Node *idx, Type *pty, Token *tok) {
    int sz = pty->base->size;
    if (pty->base->kind == TY_VOID || pty->base->kind == TY_FUNC) sz = 1;   /* gcc extension */
    else if (sz < 0) {
        error_tok(tok, "arithmetic on pointer to incomplete type '%s'", type_name(pty->base));
        sz = 1;
    }
    idx = new_cast(promote(idx), ty_long);
    if (sz == 1) return idx;
    if (idx->kind == ND_NUM) return new_num(idx->val * sz, ty_long, tok);
    return new_binary(ND_MUL, idx, new_num(sz, ty_long, tok), ty_long, tok);
}

static Node *new_add(Node *l, Node *r, Token *tok) {
    l = rvalue(l);
    r = rvalue(r);
    if (is_numeric(l->ty) && is_numeric(r->ty)) return binary_op(ND_ADD, l, r, tok);
    if (l->ty->kind == TY_PTR && r->ty->kind == TY_PTR) {
        error_tok(tok, "invalid operands to binary + (have '%s' and '%s')", type_name(l->ty), type_name(r->ty));
        return l;
    }
    if (is_integer(l->ty) && r->ty->kind == TY_PTR) {
        Node *t = l;
        l = r;
        r = t;
    }
    if (l->ty->kind != TY_PTR || !is_integer(r->ty)) {
        error_tok(tok, "invalid operands to binary + (have '%s' and '%s')", type_name(l->ty), type_name(r->ty));
        return l;
    }
    return new_binary(ND_ADD, l, pointer_scale(r, l->ty, tok), l->ty, tok);
}

static Node *new_sub(Node *l, Node *r, Token *tok) {
    l = rvalue(l);
    r = rvalue(r);
    if (is_numeric(l->ty) && is_numeric(r->ty)) return binary_op(ND_SUB, l, r, tok);
    if (l->ty->kind == TY_PTR && r->ty->kind == TY_PTR) {
        if (!type_compatible(l->ty->base, r->ty->base))
            error_tok(tok, "invalid operands to binary - (have '%s' and '%s')", type_name(l->ty), type_name(r->ty));
        int sz = l->ty->base->size;
        if (l->ty->base->kind == TY_VOID || sz <= 0) sz = 1;
        Node *d = new_binary(ND_SUB, new_cast(l, ty_long), new_cast(r, ty_long), ty_long, tok);
        if (sz == 1) return d;
        return new_binary(ND_DIV, d, new_num(sz, ty_long, tok), ty_long, tok);
    }
    if (l->ty->kind == TY_PTR && is_integer(r->ty))
        return new_binary(ND_SUB, l, pointer_scale(r, l->ty, tok), l->ty, tok);
    error_tok(tok, "invalid operands to binary - (have '%s' and '%s')", type_name(l->ty), type_name(r->ty));
    return l;
}

static const char *op_name(NodeKind k) {
    switch (k) {
    case ND_ADD: return "+"; case ND_SUB: return "-"; case ND_MUL: return "*"; case ND_DIV: return "/";
    case ND_MOD: return "%"; case ND_BITAND: return "&"; case ND_BITOR: return "|"; case ND_BITXOR: return "^";
    case ND_SHL: return "<<"; case ND_SHR: return ">>"; case ND_EQ: return "=="; case ND_NE: return "!=";
    case ND_LT: return "<"; case ND_LE: return "<="; default: return "?";
    }
}

/* Arithmetic, bitwise, shift and comparison operators with C typing. */
static Node *binary_op(NodeKind kind, Node *l, Node *r, Token *tok) {
    l = rvalue(l);
    r = rvalue(r);
    Type *lt = l->ty, *rt = r->ty;
    if (kind == ND_EQ || kind == ND_NE || kind == ND_LT || kind == ND_LE) {
        if (lt->kind == TY_PTR || rt->kind == TY_PTR) {
            if (lt->kind == TY_PTR && rt->kind == TY_PTR) {
                if (lt->base->kind != TY_VOID && rt->base->kind != TY_VOID && !type_compatible(lt->base, rt->base))
                    warn_tok(tok, "comparison of distinct pointer types lacks a cast");
            } else if (lt->kind == TY_PTR ? !is_integer(rt) : !is_integer(lt)) {
                error_tok(tok, "invalid operands to binary %s (have '%s' and '%s')", op_name(kind), type_name(lt), type_name(rt));
            } else if (!is_null_constant(lt->kind == TY_PTR ? r : l)) {
                warn_tok(tok, "comparison between pointer and integer");
            }
            return new_binary(kind, new_cast(l, ty_ulong), new_cast(r, ty_ulong), ty_int, tok);
        }
        if (!is_numeric(lt) || !is_numeric(rt)) {
            error_tok(tok, "invalid operands to binary %s (have '%s' and '%s')", op_name(kind), type_name(lt), type_name(rt));
            return new_num(0, ty_int, tok);
        }
        Type *ct = common_type(promoted_type(l), promoted_type(r));
        check_ldouble(ct, tok);
        if (opt_wextra && is_integer(ct) && ct->is_unsigned && (kind == ND_LT || kind == ND_LE)) {
            Node *sgn = !promoted_type(l)->is_unsigned ? l : !promoted_type(r)->is_unsigned ? r : NULL;
            if (sgn && is_integer(sgn->ty) && !(sgn->kind == ND_NUM && sgn->val >= 0))
                warn_tok(tok, "comparison of integer expressions of different signedness: '%s' and '%s'",
                         type_name(promoted_type(l)), type_name(promoted_type(r)));
        }
        return new_binary(kind, new_cast(promote(l), ct), new_cast(promote(r), ct), ty_int, tok);
    }
    if (kind == ND_SHL || kind == ND_SHR) {
        if (!is_integer(lt) || !is_integer(rt)) {
            error_tok(tok, "invalid operands to binary %s (have '%s' and '%s')", op_name(kind), type_name(lt), type_name(rt));
            return new_num(0, ty_int, tok);
        }
        Type *pt = promoted_type(l);
        Node *pr = promote(r);
        if (pr->kind == ND_NUM && (pr->val < 0 || pr->val >= pt->size * 8))
            warn_tok(tok, pr->val < 0 ? "%s shift count is negative" : "%s shift count >= width of type",
                     kind == ND_SHL ? "left" : "right");
        return new_binary(kind, new_cast(promote(l), pt), pr, pt, tok);
    }
    int int_only = kind == ND_MOD || kind == ND_BITAND || kind == ND_BITOR || kind == ND_BITXOR;
    if (int_only ? (!is_integer(lt) || !is_integer(rt)) : (!is_numeric(lt) || !is_numeric(rt))) {
        error_tok(tok, "invalid operands to binary %s (have '%s' and '%s')", op_name(kind), type_name(lt), type_name(rt));
        return new_num(0, ty_int, tok);
    }
    Type *ct = common_type(promoted_type(l), promoted_type(r));
    check_ldouble(ct, tok);
    Node *pr = new_cast(promote(r), ct);
    if ((kind == ND_DIV || kind == ND_MOD) && is_integer(ct) && pr->kind == ND_NUM && pr->val == 0)
        warn_tok(tok, "division by zero");
    return new_binary(kind, new_cast(promote(l), ct), pr, ct, tok);
}

static Node *multiplicative(Token **rest, Token *tok) {
    Node *n = cast_expr(&tok, tok);
    for (;;) {
        Token *op = tok;
        if (equal(tok, "*")) n = binary_op(ND_MUL, n, cast_expr(&tok, tok->next), op);
        else if (equal(tok, "/")) n = binary_op(ND_DIV, n, cast_expr(&tok, tok->next), op);
        else if (equal(tok, "%")) n = binary_op(ND_MOD, n, cast_expr(&tok, tok->next), op);
        else break;
    }
    *rest = tok;
    return n;
}

static Node *additive(Token **rest, Token *tok) {
    Node *n = multiplicative(&tok, tok);
    for (;;) {
        Token *op = tok;
        if (equal(tok, "+")) n = new_add(n, multiplicative(&tok, tok->next), op);
        else if (equal(tok, "-")) n = new_sub(n, multiplicative(&tok, tok->next), op);
        else break;
    }
    *rest = tok;
    return n;
}

static Node *compound_literal(Token **rest, Token *tok, Type *ty, Token *start) {
    if (!cur_fn) {
        Obj *v = new_anon_gvar(ty, start);
        gvar_initializer(rest, tok, v);
        return new_var_node(v, start);
    }
    Obj *v = new_lvar("", ty, start);
    v->is_used = 1;
    Node *init = lvar_initializer(rest, tok, v);
    Node *n = new_binary(ND_COMMA, init, new_var_node(v, start), v->ty, start);
    return n;
}

static Node *explicit_cast(Node *e, Type *ty, Token *tok) {
    e = rvalue(e);
    if (ty->kind == TY_VOID) return new_cast(e, ty_void);
    if (ty->kind == TY_STRUCT || ty->kind == TY_UNION || ty->kind == TY_ARRAY || ty->kind == TY_FUNC) {
        error_tok(tok, "conversion to non-scalar type requested");
        return e;
    }
    if (!is_scalar(e->ty)) {
        error_tok(tok, "used %s type value where scalar is required", type_name(e->ty));
        return new_num(0, ty, tok);
    }
    if (ty->kind == TY_PTR && is_flonum(e->ty)) {
        error_tok(tok, "cannot convert to a pointer type");
        return new_num(0, ty, tok);
    }
    if (is_flonum(ty) && e->ty->kind == TY_PTR) {
        error_tok(tok, "pointer value used where a floating-point was expected");
        return new_num(0, ty_double, tok);
    }
    Node *c = new_cast(e, ty);
    if (c == e && e->kind != ND_NUM) {
        /* keep a cast node so the result is not an lvalue */
        c = new_node(ND_CAST, tok);
        c->lhs = e;
        c->ty = ty;
    }
    return c;
}

static Node *cast_expr(Token **rest, Token *tok) {
    if (equal(tok, "(") && is_typename(tok->next)) {
        Token *start = tok;
        Type *ty = typename(&tok, tok->next);
        tok = skip(tok, ")");
        if (equal(tok, "{")) {
            Node *n = compound_literal(&tok, tok, ty, start);
            /* postfix operators may follow a compound literal */
            n = postfix_rest(rest, tok, n);
            return n;
        }
        check_ldouble(ty, start);
        Node *e = cast_expr(rest, tok);
        return explicit_cast(e, ty, start);
    }
    return unary(rest, tok);
}

static Node *new_deref(Node *p, Token *tok) {
    p = rvalue(p);
    if (p->ty->kind != TY_PTR) {
        error_tok(tok, "invalid type argument of unary '*' (have '%s')", type_name(p->ty));
        return new_num(0, ty_int, tok);
    }
    if (p->ty->base->kind == TY_VOID) {
        warn_tok(tok, "dereferencing 'void *' pointer");
    }
    if (p->ty->base->kind == TY_FUNC) return p;     /* *fp is fp */
    check_ldouble(p->ty->base, tok);
    return new_unary(ND_DEREF, p, p->ty->base, tok);
}

static Type *sizeof_type(Token **rest, Token *tok, int *is_type) {
    /* tok is after sizeof/_Alignof */
    if (equal(tok, "(") && is_typename(tok->next)) {
        Token *start = tok;
        Type *ty = typename(&tok, tok->next);
        tok = skip(tok, ")");
        if (equal(tok, "{")) {
            /* sizeof (T){...} */
            Node *n = compound_literal(&tok, tok, ty, start);
            n = postfix_rest(rest, tok, n);
            *is_type = 0;
            return n->ty;
        }
        *rest = tok;
        *is_type = 1;
        return ty;
    }
    Node *n = unary(rest, tok);
    *is_type = 0;
    if (is_bitfield(n)) error_tok(tok, "'sizeof' applied to a bit-field");
    return n->ty;
}

static Node *unary2(Token **rest, Token *tok);

static Node *unary(Token **rest, Token *tok) {
    if (++expr_depth > MAX_NEST) {
        error_tok(tok, "expression nested too deeply (more than %d levels)", MAX_NEST);
        fprintf(stderr, "compilation terminated.\n");
        exit(1);
    }
    Node *n = unary2(rest, tok);
    expr_depth--;
    return n;
}

static Node *unary2(Token **rest, Token *tok) {
    if (equal(tok, "+")) {
        Node *e = cast_expr(rest, tok->next);
        if (!is_numeric(rvalue(e)->ty)) error_tok(tok, "wrong type argument to unary plus");
        return promote(e);
    }
    if (equal(tok, "-")) {
        Node *e = cast_expr(rest, tok->next);
        e = rvalue(e);
        if (!is_numeric(e->ty)) {
            error_tok(tok, "wrong type argument to unary minus");
            return e;
        }
        e = promote(e);
        if (e->kind == ND_NUM && is_integer(e->ty)) return new_num(wrap_int((int64_t)(0 - (uint64_t)e->val), e->ty), e->ty, tok);
        if (e->kind == ND_NUM && is_flonum(e->ty)) {
            Node *n = new_num(0, e->ty, tok);
            n->fval = -e->fval;
            return n;
        }
        return new_unary(ND_NEG, e, e->ty, tok);
    }
    if (equal(tok, "!")) {
        Node *e = to_bool(cast_expr(rest, tok->next));
        return new_unary(ND_NOT, e, ty_int, tok);
    }
    if (equal(tok, "~")) {
        Node *e = rvalue(cast_expr(rest, tok->next));
        if (!is_integer(e->ty)) {
            error_tok(tok, "wrong type argument to bit-complement");
            return e;
        }
        e = promote(e);
        return new_unary(ND_BITNOT, e, e->ty, tok);
    }
    if (equal(tok, "&")) {
        Node *e = cast_expr(rest, tok->next);
        if (is_bitfield(e)) {
            error_tok(tok, "cannot take address of bit-field");
            return e;
        }
        if (e->kind == ND_COMMA && e->rhs->kind == ND_VAR && e->rhs->var->name[0] == 0) {
            /* &(compound literal) */
            return new_binary(ND_COMMA, e->lhs, new_unary(ND_ADDR, e->rhs, pointer_to(e->ty), tok), pointer_to(e->ty), tok);
        }
        if (!is_lvalue(e) && e->ty->kind != TY_FUNC) {
            if (!(e->ty->kind == TY_PTR && e->ty->base->kind == TY_FUNC && e->kind != ND_CAST)) {
                error_tok(tok, "lvalue required as unary '&' operand");
                return new_num(0, pointer_to(e->ty), tok);
            }
            return e;
        }
        if (e->kind == ND_VAR) e->var->is_referenced = 1;
        return new_unary(ND_ADDR, e, pointer_to(e->ty), tok);
    }
    if (equal(tok, "*")) {
        Node *e = cast_expr(rest, tok->next);
        return new_deref(e, tok);
    }
    if (equal(tok, "++") || equal(tok, "--")) {
        Token *op = tok;
        Node *e = unary(rest, tok->next);
        if (!is_scalar(e->ty)) {
            error_tok(op, "wrong type argument to %s", equal(op, "++") ? "increment" : "decrement");
            return e;
        }
        return compound_assign(equal(op, "++") ? ND_ADD : ND_SUB, e, new_num(1, ty_int, op), op);
    }
    if (equal(tok, "sizeof")) {
        int is_type;
        Type *ty = sizeof_type(rest, tok->next, &is_type);
        if (ty->kind == TY_FUNC) {
            warn_tok(tok, "invalid application of 'sizeof' to a function type");
            return new_num(1, ty_ulong, tok);
        }
        if (ty->kind == TY_VOID) return new_num(1, ty_ulong, tok);
        if (ty->size < 0) {
            error_tok(tok, "invalid application of 'sizeof' to incomplete type '%s'", type_name(ty));
            return new_num(1, ty_ulong, tok);
        }
        return new_num(ty->size, ty_ulong, tok);
    }
    if (equal(tok, "_Alignof") || equal(tok, "__alignof__") || equal(tok, "__alignof")) {
        int is_type;
        Type *ty = sizeof_type(rest, tok->next, &is_type);
        return new_num(ty->align, ty_ulong, tok);
    }
    if (equal(tok, "__extension__")) return cast_expr(rest, tok->next);
    if (equal(tok, "&&")) {
        error_tok(tok, "labels as values (&&label) are not supported");
        *rest = tok->next->next;
        return new_num(0, pointer_to(ty_void), tok);
    }
    return postfix(rest, tok);
}

static Member *find_member_name(Type *ty, Token *name) {
    for (Member *m = ty->members; m; m = m->next) {
        if (!m->name) {
            if ((m->ty->kind == TY_STRUCT || m->ty->kind == TY_UNION) && find_member_name(m->ty, name)) return m;
            continue;
        }
        if (m->name->len == name->len && !memcmp(m->name->loc, name->loc, name->len)) return m;
    }
    return NULL;
}

/* After an error in an lvalue: something of type int that can still be assigned to,
 * so that one mistake gives one message. */
static Node *dummy_lvalue(Token *tok) {
    if (!cur_fn) return new_num(0, ty_int, tok);
    return new_var_node(new_temp(ty_int, tok), tok);
}

static Node *struct_ref(Node *n, Token *name) {
    Type *ty = n->ty;
    if (ty->kind != TY_STRUCT && ty->kind != TY_UNION) {
        error_tok(name, "request for member '%.*s' in something not a structure or union", name->len, name->loc);
        return dummy_lvalue(name);
    }
    if (ty->size < 0) {
        error_tok(name, "invalid use of incomplete type '%s'", type_name(ty));
        return dummy_lvalue(name);
    }
    for (;;) {
        Member *m = find_member_name(ty, name);
        if (!m) {
            error_tok(name, "'%s' has no member named '%.*s'", type_name(n->ty), name->len, name->loc);
            return dummy_lvalue(name);
        }
        n = member_access(n, m, name);
        check_ldouble(m->ty, name);
        if (m->name) return n;
        ty = m->ty;
    }
}

static Node *funcall(Token **rest, Token *tok, Node *fn);

static Node *postfix_rest(Token **rest, Token *tok, Node *n) {
    for (;;) {
        if (equal(tok, "(")) {
            n = funcall(&tok, tok->next, n);
            continue;
        }
        if (equal(tok, "[")) {
            Token *op = tok;
            Node *idx = expr(&tok, tok->next);
            tok = skip(tok, "]");
            Node *a = rvalue(n), *b = rvalue(idx);
            if (a->ty->kind != TY_PTR && b->ty->kind != TY_PTR) {
                error_tok(op, "subscripted value is neither array nor pointer");
                continue;
            }
            n = new_deref(new_add(a, b, op), op);
            continue;
        }
        if (equal(tok, ".")) {
            n = struct_ref(n, tok->next);
            get_ident(tok->next);
            tok = tok->next->next;
            continue;
        }
        if (equal(tok, "->")) {
            Node *p = rvalue(n);
            if (p->ty->kind != TY_PTR) {
                error_tok(tok, "invalid type argument of '->' (have '%s')", type_name(p->ty));
                get_ident(tok->next);
                tok = tok->next->next;
                continue;
            }
            n = new_unary(ND_DEREF, p, p->ty->base, tok);
            n = struct_ref(n, tok->next);
            get_ident(tok->next);
            tok = tok->next->next;
            continue;
        }
        if (equal(tok, "++")) {
            n = post_incdec(n, 1, tok);
            tok = tok->next;
            continue;
        }
        if (equal(tok, "--")) {
            n = post_incdec(n, -1, tok);
            tok = tok->next;
            continue;
        }
        *rest = tok;
        return n;
    }
}

static Node *postfix(Token **rest, Token *tok) {
    Node *n = primary(&tok, tok);
    return postfix_rest(rest, tok, n);
}

static Node *funcall(Token **rest, Token *tok, Node *fn) {
    Token *start = tok;
    Node *f = rvalue(fn);
    Type *fty = NULL;
    if (f->ty->kind == TY_PTR && f->ty->base->kind == TY_FUNC) fty = f->ty->base;
    if (!fty) {
        error_tok(fn->tok, "called object is not a function or function pointer");
        fty = func_type(ty_int);
        fty->is_oldstyle = 1;
    }
    if (!cur_fn) error_tok(start, "function call in a constant expression");
    Node head = {0}, *cur = &head;
    Type *param = fty->params;
    int nargs = 0;
    while (!equal(tok, ")")) {
        if (nargs) tok = skip(tok, ",");
        Node *a = assign(&tok, tok);
        a = rvalue(a);
        nargs++;
        if (param) {
            char *what = aformat("passing argument %d of '%s'", nargs,
                                 fn->kind == ND_VAR ? fn->var->name : "function");
            /* reuse the assignment conversions; message reads like gcc's */
            if (param->kind == TY_STRUCT || param->kind == TY_UNION) {
                if (!type_compatible(param, a->ty))
                    error_tok(a->tok, "incompatible type for argument %d of '%s'", nargs, fn->kind == ND_VAR ? fn->var->name : "function");
            } else {
                a = assign_convert(a, param, a->tok, what);
            }
            param = param->next;
        } else {
            if (!fty->is_variadic && !fty->is_oldstyle) {
                error_tok(a->tok, "too many arguments to function '%s'", fn->kind == ND_VAR ? fn->var->name : "function");
            }
            /* default argument promotions */
            if (a->ty->kind == TY_FLOAT) a = new_cast(a, ty_double);
            else if (is_integer(a->ty)) a = promote(a);
            else if (a->ty->kind == TY_VOID) error_tok(a->tok, "invalid use of void expression");
            check_ldouble(a->ty, a->tok);
        }
        cur = cur->next = a;
    }
    if (param) error_tok(tok, "too few arguments to function '%s'", fn->kind == ND_VAR ? fn->var->name : "function");
    *rest = skip(tok, ")");
    Node *n = new_unary(ND_FUNCALL, f, fty->base, start);
    n->func_ty = fty;
    n->args = head.next;
    check_ldouble(fty->base, start);
    if ((fty->base->kind == TY_STRUCT || fty->base->kind == TY_UNION) && cur_fn) {
        if (fty->base->size < 0) error_tok(start, "calling function with incomplete return type '%s'", type_name(fty->base));
        n->ret_buf = new_temp(fty->base, start);
    }
    return n;
}

/* ---- builtins ----------------------------------------------------------------------------- */
static Node *builtin_call(Token **rest, Token *tok, int *handled) {
    *handled = 1;
    char *name = tok_str(tok);
    Token *start = tok;
    if (!strcmp(name, "__builtin_va_start")) {
        tok = skip(tok->next, "(");
        Node *ap = assign(&tok, tok);
        if (equal(tok, ",")) assign(&tok, tok->next);
        *rest = skip(tok, ")");
        if (!cur_fn || !cur_fn->ty->is_variadic) error_tok(start, "'va_start' used in function with fixed arguments");
        Node *n = new_unary(ND_VA_START, rvalue(ap), ty_void, start);
        return n;
    }
    if (!strcmp(name, "__builtin_va_end")) {
        tok = skip(tok->next, "(");
        Node *ap = assign(&tok, tok);
        *rest = skip(tok, ")");
        return new_cast(rvalue(ap), ty_void);
    }
    if (!strcmp(name, "__builtin_va_copy")) {
        tok = skip(tok->next, "(");
        Node *d = assign(&tok, tok);
        tok = skip(tok, ",");
        Node *s = assign(&tok, tok);
        *rest = skip(tok, ")");
        return new_binary(ND_VA_COPY, rvalue(d), rvalue(s), ty_void, start);
    }
    if (!strcmp(name, "__builtin_va_arg")) {
        tok = skip(tok->next, "(");
        Node *ap = assign(&tok, tok);
        tok = skip(tok, ",");
        Type *ty = typename(&tok, tok);
        *rest = skip(tok, ")");
        check_ldouble(ty, start);
        Node *n = new_unary(ND_VA_ARG, rvalue(ap), pointer_to(ty), start);
        if (ty->kind == TY_STRUCT || ty->kind == TY_UNION) n->var = new_temp(ty, start);
        return new_unary(ND_DEREF, n, ty, start);
    }
    if (!strcmp(name, "__builtin_offsetof")) {
        tok = skip(tok->next, "(");
        Type *ty = typename(&tok, tok);
        tok = skip(tok, ",");
        int64_t off = 0;
        Type *t = ty;
        for (int first = 1;; first = 0) {
            if (first || equal(tok, ".")) {
                if (!first) tok = tok->next;
                Token *nm = tok;
                get_ident(nm);
                if (t->kind != TY_STRUCT && t->kind != TY_UNION) syntax_error(nm, "offsetof applied to a non-struct type");
                for (;;) {
                    Member *m = find_member_name(t, nm);
                    if (!m) syntax_error(nm, "'%s' has no member named '%.*s'", type_name(t), nm->len, nm->loc);
                    off += m->offset;
                    t = m->ty;
                    if (m->name) break;
                }
                tok = nm->next;
            } else if (equal(tok, "[")) {
                int64_t i = const_expr(&tok, tok->next);
                tok = skip(tok, "]");
                if (t->kind != TY_ARRAY) syntax_error(tok, "subscript in offsetof of a non-array");
                off += i * t->base->size;
                t = t->base;
            } else {
                break;
            }
        }
        *rest = skip(tok, ")");
        return new_num(off, ty_ulong, start);
    }
    if (!strcmp(name, "__builtin_expect") || !strcmp(name, "__builtin_expect_with_probability")) {
        tok = skip(tok->next, "(");
        Node *e = assign(&tok, tok);
        while (consume(&tok, tok, ",")) assign(&tok, tok);
        *rest = skip(tok, ")");
        return rvalue(e);
    }
    if (!strcmp(name, "__builtin_constant_p")) {
        tok = skip(tok->next, "(");
        Node *e = assign(&tok, tok);
        *rest = skip(tok, ")");
        int ok = 1;
        if (is_integer(e->ty)) const_expr_value(e, &ok);
        else ok = 0;
        return new_num(ok, ty_int, start);
    }
    if (!strcmp(name, "__builtin_huge_val") || !strcmp(name, "__builtin_inf") ||
        !strcmp(name, "__builtin_huge_valf") || !strcmp(name, "__builtin_inff") ||
        !strcmp(name, "__builtin_nan") || !strcmp(name, "__builtin_nanf")) {
        tok = skip(tok->next, "(");
        if (!equal(tok, ")")) assign(&tok, tok);
        *rest = skip(tok, ")");
        int is_f = name[strlen(name) - 1] == 'f';
        Node *n = new_num(0, is_f ? ty_float : ty_double, start);
        double zero = 0.0;
        if (strstr(name, "nan")) {
            uint64_t bits = 0x7ff8000000000000ull;
            memcpy(&n->fval, &bits, 8);
        } else {
            n->fval = 1.0 / zero;
        }
        (void)zero;
        return n;
    }
    if (!strcmp(name, "__builtin_isnan") || !strcmp(name, "__builtin_isinf") ||
        !strcmp(name, "__builtin_isfinite") || !strcmp(name, "__builtin_signbit") ||
        !strcmp(name, "__builtin_isinf_sign")) {
        tok = skip(tok->next, "(");
        Node *e = rvalue(assign(&tok, tok));
        *rest = skip(tok, ")");
        if (!is_flonum(e->ty)) e = new_cast(e, ty_double);
        Node *n = new_unary(ND_BUILTIN, e, ty_int, start);
        n->builtin = !strcmp(name, "__builtin_isnan") ? BI_ISNAN : !strcmp(name, "__builtin_isfinite") ? BI_ISFINITE
                   : !strcmp(name, "__builtin_signbit") ? BI_SIGNBIT : BI_ISINF;
        return n;
    }
    static const struct { const char *n; int bi; Type **arg, **ret; } bits[] = {
        {"__builtin_bswap16", BI_BSWAP16, &ty_ushort, &ty_ushort}, {"__builtin_bswap32", BI_BSWAP32, &ty_uint, &ty_uint},
        {"__builtin_bswap64", BI_BSWAP64, &ty_ulong, &ty_ulong}, {"__builtin_clz", BI_CLZ, &ty_uint, &ty_int},
        {"__builtin_clzl", BI_CLZL, &ty_ulong, &ty_int}, {"__builtin_clzll", BI_CLZL, &ty_ulong, &ty_int},
        {"__builtin_ctz", BI_CTZ, &ty_uint, &ty_int}, {"__builtin_ctzl", BI_CTZL, &ty_ulong, &ty_int},
        {"__builtin_ctzll", BI_CTZL, &ty_ulong, &ty_int}, {"__builtin_popcount", BI_POPCOUNT, &ty_uint, &ty_int},
        {"__builtin_popcountl", BI_POPCOUNT, &ty_ulong, &ty_int}, {"__builtin_popcountll", BI_POPCOUNT, &ty_ulong, &ty_int},
    };
    for (size_t i = 0; i < sizeof bits / sizeof *bits; i++) {
        if (strcmp(name, bits[i].n)) continue;
        tok = skip(tok->next, "(");
        Node *e = assign(&tok, tok);
        *rest = skip(tok, ")");
        e = rvalue(e);
        if (!is_integer(e->ty)) error_tok(e->tok, "argument of '%s' must be an integer", name);
        Node *n = new_unary(ND_BUILTIN, new_cast(promote(e), *bits[i].arg), *bits[i].ret, start);
        n->builtin = bits[i].bi;
        return n;
    }
    if (!strcmp(name, "__builtin_trap") || !strcmp(name, "__builtin_unreachable") || !strcmp(name, "__builtin_abort")) {
        tok = skip(tok->next, "(");
        *rest = skip(tok, ")");
        Node *n = new_node(ND_BUILTIN, start);
        n->builtin = BI_TRAP;
        n->ty = ty_void;
        return n;
    }
    if (!strcmp(name, "__builtin_alloca")) {
        error_tok(tok, "alloca is not supported by this compiler");
    }
    *handled = 0;
    return NULL;
}

/* __builtin_memcpy etc. are the library functions */
static Token *builtin_alias(Token *tok) {
    static const char *names[] = {
        "memcpy", "memset", "memmove", "memcmp", "strlen", "strcmp", "strcpy", "strncpy",
        "strcat", "strchr", "strrchr", "printf", "puts", "putchar", "abort", "exit", "malloc",
        "free", "abs", "labs", "fabs", "sqrt", "strncmp", "sprintf", "snprintf", "calloc",
        "realloc",
    };
    if (tok->len < 11 || memcmp(tok->loc, "__builtin_", 10)) return NULL;
    for (size_t i = 0; i < sizeof names / sizeof *names; i++) {
        if ((int)strlen(names[i]) == tok->len - 10 && !memcmp(tok->loc + 10, names[i], tok->len - 10)) {
            Token *t = copy_token(tok);
            t->loc += 10;
            t->len -= 10;
            t->next = tok->next;
            return t;
        }
    }
    return NULL;
}

static Obj *implicit_function(Token *tok) {
    char *name = tok_str(tok);
    Obj *g = hm_get(&global_names, name, (int)strlen(name));
    if (!g) {
        warn_tok(tok, "implicit declaration of function '%s'", name);
        Type *ft = func_type(ty_int);
        ft->is_oldstyle = 1;
        VarAttr a = {0};
        declare_global(tok, ft, &a, &g);
    }
    /* make the name visible at file scope from now on */
    Scope *s = scope;
    while (s->up) s = s->up;
    Binding *b = aalloc(sizeof *b);
    b->name = tok->loc;
    b->len = tok->len;
    b->depth = 0;
    b->kind = B_VAR;
    b->var = g;
    Binding *inner = hm_get(&ident_map, tok->loc, tok->len);
    if (!inner) {
        b->scope_next = s->idents;
        s->idents = b;
        hm_put(&ident_map, tok->loc, tok->len, b);
    }
    return g;
}

static Node *primary(Token **rest, Token *tok) {
    Token *start = tok;
    if (equal(tok, "(") && equal(tok->next, "{")) {
        /* GNU statement expression */
        if (!cur_fn) syntax_error(tok, "braced-group within expression allowed only inside a function");
        Node *n = new_node(ND_STMT_EXPR, tok);
        Node *blk = compound_stmt(&tok, tok->next->next);
        n->body = blk->body;
        *rest = skip(tok, ")");
        Node *last = n->body;
        while (last && last->next) last = last->next;
        n->ty = ty_void;
        if (last && last->kind == ND_EXPR_STMT) {
            Node *v = rvalue(last->lhs);
            last->lhs = v;
            n->ty = v->ty;
        }
        return n;
    }
    if (equal(tok, "(")) {
        Node *n = expr(&tok, tok->next);
        *rest = skip(tok, ")");
        return n;
    }
    if (tok->kind == TK_NUM) {
        check_ldouble(tok->ty, tok);
        Node *n = new_num(tok->ival, tok->ty, tok);
        n->fval = tok->fval;
        *rest = tok->next;
        return n;
    }
    if (tok->kind == TK_CHAR) {
        *rest = tok->next;
        return new_num(tok->ival, tok->ty, tok);
    }
    if (tok->kind == TK_STR) {
        Token *s = string_literal(rest, tok);
        Obj *v = new_string_literal(s->str, s->strsize, s->ty, tok);
        return new_var_node(v, tok);
    }
    if (equal(tok, "_Generic")) syntax_error(tok, "_Generic is not supported by this compiler");
    if (equal(tok, "__builtin_va_arg") || equal(tok, "__builtin_va_start") || equal(tok, "__builtin_va_end") ||
        equal(tok, "__builtin_va_copy") || equal(tok, "__builtin_offsetof") ||
        (tok->kind == TK_IDENT && tok->len > 10 && !memcmp(tok->loc, "__builtin_", 10))) {
        int handled;
        Node *n = builtin_call(rest, tok, &handled);
        if (handled) return n;
        Token *alias = builtin_alias(tok);
        if (alias) tok = alias;
    }
    if (tok->kind == TK_IDENT) {
        if (equal(tok, "__func__") || equal(tok, "__FUNCTION__") || equal(tok, "__PRETTY_FUNCTION__")) {
            Binding *b = find_ident(tok);
            if (!b) {
                if (!cur_fn) {
                    error_tok(tok, "'__func__' is not defined outside of function scope");
                    *rest = tok->next;
                    return new_num(0, ty_int, tok);
                }
                char *s = cur_fn->name;
                int n = (int)strlen(s) + 1;
                Obj *v = new_string_literal(astrdup(s), n, array_of(ty_char, n), tok);
                *rest = tok->next;
                return new_var_node(v, tok);
            }
        }
        Binding *b = find_ident(tok);
        if (b && b->kind == B_VAR) {
            *rest = tok->next;
            Node *n = new_var_node(b->var, start);
            b->var->is_referenced = 1;
            check_ldouble(b->var->ty, tok);
            return n;
        }
        if (b && b->kind == B_ENUMCONST) {
            *rest = tok->next;
            return new_num(b->val, b->ty, start);
        }
        if (b && b->kind == B_TYPEDEF) syntax_error(tok, "unexpected type name '%.*s': expected expression", tok->len, tok->loc);
        if (equal(tok->next, "(")) {
            Obj *g = implicit_function(tok);
            *rest = tok->next;
            g->is_referenced = 1;
            return new_var_node(g, start);
        }
        error_tok(tok, "'%.*s' undeclared", tok->len, tok->loc);
        /* declare it as an int to avoid a cascade of errors */
        if (scope) {
            Binding *nb = bind_ident(tok, B_VAR);
            nb->var = cur_fn ? new_lvar(tok_str(tok), ty_int, NULL) : new_gvar(tok_str(tok), ty_int, tok);
            nb->var->is_used = 1;
            if (!cur_fn) nb->var->is_extern = 1;
            *rest = tok->next;
            return new_var_node(nb->var, tok);
        }
        *rest = tok->next;
        return new_num(0, ty_int, tok);
    }
    if (tok->kind == TK_EOF) syntax_error(tok, "expected expression at end of input");
    syntax_error(tok, "expected expression before '%.*s'", tok->len, tok->loc);
}

/* ---- functions ------------------------------------------------------------------------- */
static void resolve_gotos(void) {
    for (Node *g = cur_gotos; g; g = g->goto_next) {
        Node *l = cur_labels;
        for (; l; l = l->goto_next)
            if (!strcmp(g->label, l->label)) break;
        if (l) g->unique_label = l->unique_label;
        else error_tok(g->tok, "label '%s' used but not defined", g->label);
    }
    cur_gotos = cur_labels = NULL;
}

static Token *function_def(Token *tok, Type *ty, Token *name, VarAttr *attr) {
    Obj *fn;
    declare_global(name, ty, attr, &fn);
    if (fn->is_definition) error_tok(name, "redefinition of '%s'", fn->name);
    fn->ty = ty;    /* the definition's parameter names */
    fn->is_function = 1;
    fn->is_definition = 1;
    if (attr->is_static) fn->is_static = 1;
    if (attr->is_inline && !attr->is_extern) fn->is_inline = 1;
    Binding *gb = find_ident(name);
    if (!gb || gb->depth != 0 || gb->kind != B_VAR) {
        gb = bind_ident(name, B_VAR);
    }
    gb->var = fn;
    if (ty->base->kind == TY_STRUCT || ty->base->kind == TY_UNION) {
        if (ty->base->size < 0) error_tok(name, "return type is an incomplete type");
    }
    check_ldouble(ty->base, name);
    cur_fn = fn;
    fn->locals = NULL;
    enter_scope();
    int np = 0;
    for (Type *p = ty->params; p; p = p->next) np++;
    fn->params = aalloc(sizeof(Obj *) * (np ? np : 1));
    fn->nparams = 0;
    for (Type *p = ty->params; p; p = p->next) {
        if (!p->name) {
            error_tok(name, "parameter name omitted");
            continue;
        }
        if (p->size < 0) error_tok(p->name, "parameter '%.*s' has incomplete type", p->name->len, p->name->loc);
        check_ldouble(p, p->name);
        Obj *v = new_lvar(tok_str(p->name), p, p->name);
        v->is_param = 1;
        Binding *b = find_ident(p->name);
        if (b && b->depth == scope_depth) error_tok(p->name, "redefinition of parameter '%.*s'", p->name->len, p->name->loc);
        b = bind_ident(p->name, B_VAR);
        b->var = v;
        fn->params[fn->nparams++] = v;
    }
    if (ty->is_variadic) fn->va_area = new_temp(array_of(ty_char, 176), name);
    if (ty->base->kind == TY_STRUCT || ty->base->kind == TY_UNION) fn->ret_ptr = new_temp(pointer_to(ty_void), name);
    /* __func__ */
    tok = skip(tok, "{");
    Node *body = compound_stmt(&tok, tok);
    fn->body = body;
    leave_scope();
    resolve_gotos();
    cur_fn = NULL;
    return tok;
}

/* ---- top level -------------------------------------------------------------------------- */
static Token *sync_toplevel(Token *tok) {
    int depth = 0;
    while (tok->kind != TK_EOF) {
        if (equal(tok, "{")) depth++;
        else if (equal(tok, "}")) {
            if (depth <= 1) {
                tok = tok->next;
                if (equal(tok, ";")) tok = tok->next;
                return tok;
            }
            depth--;
        } else if (equal(tok, ";") && depth == 0) {
            return tok->next;
        }
        tok = tok->next;
    }
    return tok;
}

static Token *global_declaration(Token *tok) {
    if (equal(tok, "_Static_assert")) {
        Token *t = tok;
        tok = skip(tok->next, "(");
        int64_t v = const_expr(&tok, tok);
        if (consume(&tok, tok, ",")) tok = tok->next;
        tok = skip(tok, ")");
        tok = skip(tok, ";");
        if (!v) error_tok(t, "static assertion failed");
        return tok;
    }
    if (equal(tok, ";")) return tok->next;
    if (equal(tok, "asm") || equal(tok, "__asm__")) {
        error_tok(tok, "inline assembly is not supported by this compiler");
        while (!equal(tok, ";") && tok->kind != TK_EOF) tok = tok->next;
        return skip(tok, ";");
    }
    VarAttr attr = {0};
    Token *start = tok;
    Type *base;
    if (!is_typename(tok)) {
        if (tok->kind == TK_IDENT && (equal(tok->next, "(") ))
            warn_tok(tok, "return type defaults to 'int'");
        else if (tok->kind == TK_IDENT)
            error_tok(tok, "unknown type name '%.*s'", tok->len, tok->loc);
        else
            syntax_error(tok, "expected a declaration before '%.*s'", tok->len, tok->loc);
        base = ty_int;
        if (tok->kind == TK_IDENT && !equal(tok->next, "(")) tok = tok->next;
    } else {
        base = declspec(&tok, tok, &attr);
    }
    (void)start;
    if (consume(&tok, tok, ";")) return tok;
    int first = 1;
    while (!equal(tok, ";")) {
        if (!first) tok = skip(tok, ",");
        Token *name = NULL;
        memset(&declarator_attr, 0, sizeof declarator_attr);
        Type *ty = declarator(&tok, tok, base, &name);
        VarAttr a2 = attr;
        if (declarator_attr.align > a2.align) a2.align = declarator_attr.align;
        tok = skip_attributes(tok, &a2, NULL);
        if (!name) syntax_error(tok, "expected an identifier");
        if (attr.is_typedef) {
            Binding *b = find_ident(name);
            if (b && b->depth == 0 && !(b->kind == B_TYPEDEF && type_compatible(b->ty, ty)))
                error_tok(name, "conflicting types for '%.*s'", name->len, name->loc);
            b = bind_ident(name, B_TYPEDEF);
            b->ty = ty;
            first = 0;
            continue;
        }
        if (ty->kind == TY_FUNC && equal(tok, "{") && first) {
            return function_def(tok, ty, name, &a2);
        }
        first = 0;
        Obj *v;
        declare_global(name, ty, &a2, &v);
        Binding *b = find_ident(name);
        if (!b || b->depth != 0 || b->kind != B_VAR) {
            if (b && b->depth == 0 && b->kind != B_VAR)
                error_tok(name, "'%.*s' redeclared as different kind of symbol", name->len, name->loc);
            b = bind_ident(name, B_VAR);
        }
        b->var = v;
        if (ty->kind == TY_FUNC) {
            if (equal(tok, "=")) syntax_error(tok, "function '%.*s' is initialized like a variable", name->len, name->loc);
            continue;
        }
        if (ty->kind == TY_VOID) error_tok(name, "variable '%.*s' declared void", name->len, name->loc);
        if (equal(tok, "=")) {
            if (v->is_definition && (v->init_data))
                error_tok(name, "redefinition of '%s'", v->name);
            if (a2.is_extern) warn_tok(name, "'%s' initialized and declared 'extern'", v->name);
            v->is_extern = 0;
            v->is_definition = 1;
            gvar_initializer(&tok, tok->next, v);
            continue;
        }
        if (!a2.is_extern) {
            v->is_extern = 0;
            if (!v->is_definition) v->is_tentative = 1;
        }
    }
    return tok->next;
}

static int try_global_declaration(Token **rest, Token *tok) {
    jmp_buf jb;
    recover_point = &jb;
    if (setjmp(jb)) {
        recover_point = NULL;
        return 1;
    }
    *rest = global_declaration(tok);
    recover_point = NULL;
    return 0;
}

Obj *parse(Token *tok) {
    globals_head = globals_tail = NULL;
    hm_free(&ident_map);
    hm_free(&tag_map);
    hm_free(&global_names);
    scope = NULL;
    scope_depth = -1;
    enter_scope();
    cur_fn = NULL;
    expr_depth = stmt_depth = 0;
    while (tok->kind != TK_EOF) {
        if (try_global_declaration(&tok, tok)) {
            expr_depth = stmt_depth = 0;
            while (scope_depth > 0) leave_scope();
            cur_fn = NULL;
            brk_label = cont_label = NULL;
            cur_switch = NULL;
            cur_gotos = cur_labels = NULL;
            tok = sync_toplevel(error_token);
        }
    }
    /* tentative definitions with incomplete array type become one element */
    for (Obj *v = globals_head; v; v = v->next) {
        if (v->is_function) {
            if (!v->is_definition && v->is_static && v->is_referenced)
                warn_tok(v->tok, "'%s' used but never defined", v->name);
            continue;
        }
        if (v->is_tentative && !v->is_definition && v->ty->kind == TY_ARRAY && v->ty->size < 0) {
            warn_tok(v->tok, "array '%s' assumed to have one element", v->name);
            v->ty = array_of(v->ty->base, 1);
        }
        if ((v->is_tentative || v->is_definition) && v->ty->size < 0 && !v->is_extern)
            error_tok(v->tok, "storage size of '%s' isn't known", v->name);
    }
    return globals_head;
}
