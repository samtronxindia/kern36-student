/* type.c - C types for x86-64 (LP64): sizes, alignments, promotions and conversions.
 *
 *   type        size align        type          size align
 *   _Bool, char   1    1          long, long long 8    8
 *   short         2    2          pointers        8    8
 *   int, enum     4    4          float/double    4/8  4/8
 *   long double  16   16 (declarations only; arithmetic is rejected)
 *
 * Plain char is signed (as with gcc on x86-64). Qualifiers (const, volatile, restrict)
 * are accepted and ignored: the compiler does not optimise, so volatile needs no
 * special treatment, and programs that are valid C do not depend on const checking. */
#include "cc.h"
#include <string.h>

static Type T_void = {.kind = TY_VOID, .size = 1, .align = 1};
static Type T_bool = {.kind = TY_BOOL, .size = 1, .align = 1, .is_unsigned = 1};
static Type T_char = {.kind = TY_CHAR, .size = 1, .align = 1};
static Type T_schar = {.kind = TY_CHAR, .size = 1, .align = 1};
static Type T_uchar = {.kind = TY_CHAR, .size = 1, .align = 1, .is_unsigned = 1};
static Type T_short = {.kind = TY_SHORT, .size = 2, .align = 2};
static Type T_ushort = {.kind = TY_SHORT, .size = 2, .align = 2, .is_unsigned = 1};
static Type T_int = {.kind = TY_INT, .size = 4, .align = 4};
static Type T_uint = {.kind = TY_INT, .size = 4, .align = 4, .is_unsigned = 1};
static Type T_long = {.kind = TY_LONG, .size = 8, .align = 8};
static Type T_ulong = {.kind = TY_LONG, .size = 8, .align = 8, .is_unsigned = 1};
static Type T_llong = {.kind = TY_LLONG, .size = 8, .align = 8};
static Type T_ullong = {.kind = TY_LLONG, .size = 8, .align = 8, .is_unsigned = 1};
static Type T_float = {.kind = TY_FLOAT, .size = 4, .align = 4};
static Type T_double = {.kind = TY_DOUBLE, .size = 8, .align = 8};
static Type T_ldouble = {.kind = TY_LDOUBLE, .size = 16, .align = 16};

Type *ty_void = &T_void, *ty_bool = &T_bool, *ty_char = &T_char, *ty_schar = &T_schar,
     *ty_uchar = &T_uchar, *ty_short = &T_short, *ty_ushort = &T_ushort, *ty_int = &T_int,
     *ty_uint = &T_uint, *ty_long = &T_long, *ty_ulong = &T_ulong, *ty_llong = &T_llong,
     *ty_ullong = &T_ullong, *ty_float = &T_float, *ty_double = &T_double,
     *ty_ldouble = &T_ldouble;

int is_integer(Type *t) {
    TypeKind k = t->kind;
    return k == TY_BOOL || k == TY_CHAR || k == TY_SHORT || k == TY_INT || k == TY_LONG ||
           k == TY_LLONG || k == TY_ENUM;
}
int is_flonum(Type *t) { return t->kind == TY_FLOAT || t->kind == TY_DOUBLE || t->kind == TY_LDOUBLE; }
int is_numeric(Type *t) { return is_integer(t) || is_flonum(t); }
int is_scalar(Type *t) { return is_numeric(t) || t->kind == TY_PTR; }
int is_pointer_like(Type *t) { return t->kind == TY_PTR || t->kind == TY_ARRAY; }
int is_aggregate(Type *t) { return t->kind == TY_STRUCT || t->kind == TY_UNION || t->kind == TY_ARRAY; }

static Type *new_type(TypeKind kind, int size, int align) {
    Type *t = aalloc(sizeof *t);
    t->kind = kind;
    t->size = size;
    t->align = align;
    t->is_complete = 1;
    return t;
}

Type *copy_type(Type *t) {
    Type *n = aalloc(sizeof *n);
    *n = *t;
    n->origin = t;
    n->next = NULL;
    return n;
}

Type *unqual(Type *t) { return t; }
Type *qualified(Type *t, int is_const, int is_volatile) {
    (void)is_const;
    (void)is_volatile;
    return t;
}

Type *pointer_to(Type *base) {
    Type *t = new_type(TY_PTR, 8, 8);
    t->base = base;
    t->is_unsigned = 1;
    return t;
}

Type *array_of(Type *base, int len) {
    int sz = base->size < 0 || len < 0 ? -1 : base->size * len;
    Type *t = new_type(TY_ARRAY, sz, base->align);
    t->base = base;
    t->array_len = len;
    if (len < 0) t->is_complete = 0;
    return t;
}

Type *func_type(Type *ret) {
    Type *t = new_type(TY_FUNC, 1, 1);
    t->base = ret;
    return t;
}

Type *enum_type(void) {
    Type *t = new_type(TY_ENUM, 4, 4);
    t->enum_base = ty_uint;
    t->is_unsigned = 1;
    return t;
}

Type *struct_type(void) {
    Type *t = new_type(TY_STRUCT, -1, 1);
    t->is_complete = 0;
    return t;
}

/* integer conversion rank (C11 6.3.1.1) */
int int_rank(Type *t) {
    switch (t->kind) {
    case TY_BOOL: return 1;
    case TY_CHAR: return 2;
    case TY_SHORT: return 3;
    case TY_INT: return 4;
    case TY_ENUM: return int_rank(t->enum_base);
    case TY_LONG: return 5;
    case TY_LLONG: return 6;
    default: return 0;
    }
}

/* The integer promotions: types of lower rank than int become int (all their values fit). */
Type *integer_promote(Type *t) {
    if (t->kind == TY_ENUM) t = t->enum_base;
    if (!is_integer(t)) return t;
    if (int_rank(t) < 4) return ty_int;
    return t;
}

static Type *unsigned_of(Type *t) {
    switch (t->kind) {
    case TY_INT: return ty_uint;
    case TY_LONG: return ty_ulong;
    case TY_LLONG: return ty_ullong;
    default: return t;
    }
}

/* The usual arithmetic conversions (C11 6.3.1.8). */
Type *common_type(Type *a, Type *b) {
    if (a->kind == TY_LDOUBLE || b->kind == TY_LDOUBLE) return ty_ldouble;
    if (a->kind == TY_DOUBLE || b->kind == TY_DOUBLE) return ty_double;
    if (a->kind == TY_FLOAT || b->kind == TY_FLOAT) return ty_float;
    a = integer_promote(a);
    b = integer_promote(b);
    if (a->kind == b->kind && a->is_unsigned == b->is_unsigned) return a;
    int ra = int_rank(a), rb = int_rank(b);
    if (a->is_unsigned == b->is_unsigned) return ra >= rb ? a : b;
    Type *u = a->is_unsigned ? a : b, *s = a->is_unsigned ? b : a;
    int ru = int_rank(u), rs = int_rank(s);
    if (ru >= rs) return u;
    if (s->size > u->size) return s;
    return unsigned_of(s);
}

/* Compatibility, loosely: used for warnings and for merging declarations. */
int type_compatible(Type *a, Type *b) {
    if (a == b) return 1;
    if (a->origin) return type_compatible(a->origin, b);
    if (b->origin) return type_compatible(a, b->origin);
    if (a->kind == TY_ENUM && is_integer(b) && b->kind != TY_ENUM) return type_compatible(a->enum_base, b);
    if (b->kind == TY_ENUM && is_integer(a) && a->kind != TY_ENUM) return type_compatible(a, b->enum_base);
    if (a->kind != b->kind) {
        /* long and long long have the same representation */
        if ((a->kind == TY_LONG && b->kind == TY_LLONG) || (a->kind == TY_LLONG && b->kind == TY_LONG))
            return a->is_unsigned == b->is_unsigned;
        return 0;
    }
    switch (a->kind) {
    case TY_CHAR: case TY_SHORT: case TY_INT: case TY_LONG: case TY_LLONG:
        return a->is_unsigned == b->is_unsigned;
    case TY_FLOAT: case TY_DOUBLE: case TY_LDOUBLE: case TY_VOID: case TY_BOOL:
        return 1;
    case TY_PTR:
        return type_compatible(a->base, b->base);
    case TY_ARRAY:
        if (!type_compatible(a->base, b->base)) return 0;
        return a->array_len < 0 || b->array_len < 0 || a->array_len == b->array_len;
    case TY_FUNC: {
        if (!type_compatible(a->base, b->base)) return 0;
        if (a->is_oldstyle || b->is_oldstyle) return 1;
        if (a->is_variadic != b->is_variadic) return 0;
        Type *p = a->params, *q = b->params;
        for (; p && q; p = p->next, q = q->next)
            if (!type_compatible(p, q)) return 0;
        return !p && !q;
    }
    default:
        return 0;
    }
}

static void type_name2(StrBuf *b, Type *t, const char *inner) {
    switch (t->kind) {
    case TY_PTR: {
        int paren = t->base->kind == TY_ARRAY || t->base->kind == TY_FUNC;
        char *in = aformat(paren ? "(*%s)" : "*%s", inner);
        type_name2(b, t->base, in);
        return;
    }
    case TY_ARRAY: {
        char *in = t->array_len >= 0 ? aformat("%s[%d]", inner, t->array_len) : aformat("%s[]", inner);
        type_name2(b, t->base, in);
        return;
    }
    case TY_FUNC: {
        StrBuf p = {0};
        sb_printf(&p, "%s(", inner);
        int n = 0;
        for (Type *q = t->params; q; q = q->next) {
            if (n++) sb_puts(&p, ", ");
            StrBuf x = {0};
            type_name2(&x, q, "");
            sb_puts(&p, x.p);
            sb_free(&x);
        }
        if (t->is_variadic) sb_puts(&p, n ? ", ..." : "...");
        else if (!n && !t->is_oldstyle) sb_puts(&p, "void");
        sb_putc(&p, ')');
        char *in = astrdup(p.p);
        sb_free(&p);
        type_name2(b, t->base, in);
        return;
    }
    default:
        break;
    }
    const char *s = "?";
    switch (t->kind) {
    case TY_VOID: s = "void"; break;
    case TY_BOOL: s = "_Bool"; break;
    case TY_CHAR: s = t == ty_schar ? "signed char" : t->is_unsigned ? "unsigned char" : "char"; break;
    case TY_SHORT: s = t->is_unsigned ? "unsigned short" : "short"; break;
    case TY_INT: s = t->is_unsigned ? "unsigned int" : "int"; break;
    case TY_LONG: s = t->is_unsigned ? "unsigned long" : "long"; break;
    case TY_LLONG: s = t->is_unsigned ? "unsigned long long" : "long long"; break;
    case TY_FLOAT: s = "float"; break;
    case TY_DOUBLE: s = "double"; break;
    case TY_LDOUBLE: s = "long double"; break;
    case TY_ENUM: s = t->tag ? aformat("enum %.*s", t->tag->len, t->tag->loc) : "enum <anonymous>"; break;
    case TY_STRUCT: s = t->tag ? aformat("struct %.*s", t->tag->len, t->tag->loc) : "struct <anonymous>"; break;
    case TY_UNION: s = t->tag ? aformat("union %.*s", t->tag->len, t->tag->loc) : "union <anonymous>"; break;
    default: break;
    }
    sb_puts(b, s);
    if (*inner) {
        if (*inner != '[' && *inner != '(') sb_putc(b, ' ');
        else if (*inner == '(') sb_putc(b, ' ');
        sb_puts(b, inner);
    }
}

char *type_name(Type *t) {
    StrBuf b = {0};
    type_name2(&b, t, "");
    char *s = astrdup(b.p ? b.p : "");
    sb_free(&b);
    return s;
}

void add_type(Node *n) { (void)n; }
