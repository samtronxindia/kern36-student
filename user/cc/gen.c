/* gen.c - code generation: typed AST -> x86-64 assembly (AT&T syntax), System V ABI.
 *
 * A simple "accumulator + stack" scheme, chosen for being easy to verify:
 *   - every expression leaves its value in %rax (integers and pointers) or %xmm0 (float,
 *     double); a struct/union/array value is represented by its address in %rax;
 *   - a binary operator evaluates its right operand, pushes it, evaluates the left one
 *     and pops the right one into %rdi (or %xmm1);
 *   - integer values are kept "canonical": a value of a type narrower than 64 bits is
 *     always sign- or zero-extended to 64 bits according to its type, so comparisons and
 *     switch can use 64-bit instructions;
 *   - locals live at fixed negative offsets from %rbp; `depth` counts the 8-byte pushes
 *     so calls can keep %rsp 16-byte aligned as the ABI requires.
 * Calls follow the System V AMD64 ABI: integer/pointer arguments in rdi, rsi, rdx, rcx,
 * r8, r9; float/double in xmm0-7; structs up to 16 bytes split into eightbytes classified
 * INTEGER or SSE; larger structs on the stack; %al = number of vector registers used;
 * struct results in rax/rdx/xmm0/xmm1 or through a hidden pointer in %rdi. */
#include "cc.h"
#include <string.h>
#include <stdlib.h>

static StrBuf *out;
static int depth;
static Obj *cur_fn;
static int label_no;
static int va_gp, va_fp, va_stack;      /* named-argument usage, for va_start */
int gen_comments;

static const char *argreg64[] = {"%rdi", "%rsi", "%rdx", "%rcx", "%r8", "%r9"};

static void emit(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void emit(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    sb_putc(out, '\t');
    if (n >= (int)sizeof buf) {
        char *p = xmalloc(n + 1);
        va_start(ap, fmt);
        vsnprintf(p, n + 1, fmt, ap);
        va_end(ap);
        sb_add(out, p, n);
        free(p);
    } else {
        sb_add(out, buf, n);
    }
    sb_putc(out, '\n');
}

static int new_label(void) { return label_no++; }

static void push(void) {
    emit("push %%rax");
    depth++;
}
static void pop(const char *reg) {
    emit("pop %s", reg);
    depth--;
}
static void pushf(void) {
    emit("sub $8, %%rsp");
    emit("movsd %%xmm0, (%%rsp)");
    depth++;
}
static void popf(int reg) {
    emit("movsd (%%rsp), %%xmm%d", reg);
    emit("add $8, %%rsp");
    depth--;
}

static void gen_expr(Node *n);
static void gen_stmt(Node *n);
static void gen_addr(Node *n);

/* register names by size */
typedef struct { const char *r64, *r32, *r16, *r8; } Reg;
static const Reg R_AX = {"%rax", "%eax", "%ax", "%al"}, R_DX = {"%rdx", "%edx", "%dx", "%dl"},
                 R_CX = {"%rcx", "%ecx", "%cx", "%cl"}, R_DI = {"%rdi", "%edi", "%di", "%dil"},
                 R_SI = {"%rsi", "%esi", "%si", "%sil"}, R_8 = {"%r8", "%r8d", "%r8w", "%r8b"},
                 R_9 = {"%r9", "%r9d", "%r9w", "%r9b"};
static const Reg *argregs[] = {&R_DI, &R_SI, &R_DX, &R_CX, &R_8, &R_9};

static Type *base_int(Type *t) { return t->kind == TY_ENUM ? t->enum_base : t; }

/* ---- loads and stores ------------------------------------------------------------------ */
/* Load a value of type ty from memory operand `mem` (e.g. "(%rax)", "-8(%rbp)"). */
static void load_mem(Type *ty, const char *mem) {
    switch (ty->kind) {
    case TY_ARRAY: case TY_STRUCT: case TY_UNION: case TY_FUNC: case TY_VOID:
        return;
    case TY_FLOAT: emit("movss %s, %%xmm0", mem); return;
    case TY_DOUBLE: emit("movsd %s, %%xmm0", mem); return;
    default: break;
    }
    ty = base_int(ty);
    switch (ty->size) {
    case 1: emit(ty->is_unsigned || ty->kind == TY_BOOL ? "movzbl %s, %%eax" : "movsbq %s, %%rax", mem); return;
    case 2: emit(ty->is_unsigned ? "movzwl %s, %%eax" : "movswq %s, %%rax", mem); return;
    case 4: emit(ty->is_unsigned ? "movl %s, %%eax" : "movslq %s, %%rax", mem); return;
    default: emit("movq %s, %%rax", mem); return;
    }
}

static void load(Type *ty) { load_mem(ty, "(%rax)"); }

/* Load n bytes (1..8) at off(base) into reg, zero-extended, without reading past them. */
static void load_bytes(const Reg *r, const char *base, int off, int n) {
    switch (n) {
    case 8: emit("movq %d(%s), %s", off, base, r->r64); return;
    case 4: emit("movl %d(%s), %s", off, base, r->r32); return;
    case 2: emit("movzwl %d(%s), %s", off, base, r->r32); return;
    case 1: emit("movzbl %d(%s), %s", off, base, r->r32); return;
    }
    emit("xorl %s, %s", r->r32, r->r32);
    for (int i = n - 1; i >= 0; i--) {
        emit("shlq $8, %s", r->r64);
        emit("movzbl %d(%s), %%r11d", off + i, base);
        emit("orq %%r11, %s", r->r64);
    }
}

/* Store the low n bytes (1..8) of reg to off(base). */
static void store_bytes(const Reg *r, const char *base, int off, int n) {
    switch (n) {
    case 8: emit("movq %s, %d(%s)", r->r64, off, base); return;
    case 4: emit("movl %s, %d(%s)", r->r32, off, base); return;
    case 2: emit("movw %s, %d(%s)", r->r16, off, base); return;
    case 1: emit("movb %s, %d(%s)", r->r8, off, base); return;
    }
    emit("movq %s, %%r11", r->r64);
    for (int i = 0; i < n; i++) {
        emit("movb %%r11b, %d(%s)", off + i, base);
        emit("shrq $8, %%r11");
    }
}

/* Copy a struct: source address in %rax, destination in %rdi; result %rax = destination. */
static void copy_struct(int size) {
    if (size <= 64) {
        int off = 0;
        for (; off + 8 <= size; off += 8) {
            emit("movq %d(%%rax), %%rcx", off);
            emit("movq %%rcx, %d(%%rdi)", off);
        }
        if (off + 4 <= size) {
            emit("movl %d(%%rax), %%ecx", off);
            emit("movl %%ecx, %d(%%rdi)", off);
            off += 4;
        }
        if (off + 2 <= size) {
            emit("movzwl %d(%%rax), %%ecx", off);
            emit("movw %%cx, %d(%%rdi)", off);
            off += 2;
        }
        if (off < size) {
            emit("movzbl %d(%%rax), %%ecx", off);
            emit("movb %%cl, %d(%%rdi)", off);
        }
        emit("movq %%rdi, %%rax");
        return;
    }
    emit("movq %%rdi, %%r8");
    emit("movq %%rax, %%rsi");
    emit("movl $%d, %%ecx", size);
    emit("rep movsb");
    emit("movq %%r8, %%rax");
}

/* Store the value in %rax/%xmm0 to the address in %rdi. */
static void store(Type *ty) {
    switch (ty->kind) {
    case TY_STRUCT: case TY_UNION: case TY_ARRAY:
        copy_struct(ty->size);
        return;
    case TY_FLOAT: emit("movss %%xmm0, (%%rdi)"); return;
    case TY_DOUBLE: emit("movsd %%xmm0, (%%rdi)"); return;
    default: break;
    }
    switch (base_int(ty)->size) {
    case 1: emit("movb %%al, (%%rdi)"); return;
    case 2: emit("movw %%ax, (%%rdi)"); return;
    case 4: emit("movl %%eax, (%%rdi)"); return;
    default: emit("movq %%rax, (%%rdi)"); return;
    }
}

static void store_to_mem(Type *ty, const char *mem) {
    switch (ty->kind) {
    case TY_FLOAT: emit("movss %%xmm0, %s", mem); return;
    case TY_DOUBLE: emit("movsd %%xmm0, %s", mem); return;
    default: break;
    }
    switch (base_int(ty)->size) {
    case 1: emit("movb %%al, %s", mem); return;
    case 2: emit("movw %%ax, %s", mem); return;
    case 4: emit("movl %%eax, %s", mem); return;
    default: emit("movq %%rax, %s", mem); return;
    }
}

/* ---- conversions --------------------------------------------------------------------- */
/* Bring %rax into the canonical form of integer type ty. */
static void extend(Type *ty) {
    ty = base_int(ty);
    if (ty->kind == TY_BOOL) {
        emit("testq %%rax, %%rax");
        emit("setne %%al");
        emit("movzbl %%al, %%eax");
        return;
    }
    switch (ty->size) {
    case 1: emit(ty->is_unsigned ? "movzbl %%al, %%eax" : "movsbq %%al, %%rax"); return;
    case 2: emit(ty->is_unsigned ? "movzwl %%ax, %%eax" : "movswq %%ax, %%rax"); return;
    case 4: emit(ty->is_unsigned ? "movl %%eax, %%eax" : "movslq %%eax, %%rax"); return;
    default: return;
    }
}

static int is_u64(Type *t) {
    t = base_int(t);
    return t->kind == TY_PTR || t->kind == TY_ARRAY || t->kind == TY_FUNC || (is_integer(t) && t->size == 8 && t->is_unsigned);
}

/* %xmm0 (float/double) != 0 -> %eax = 0/1 */
static void float_to_bool(Type *ty) {
    if (ty->kind == TY_FLOAT) {
        emit("xorps %%xmm1, %%xmm1");
        emit("ucomiss %%xmm1, %%xmm0");
    } else {
        emit("xorpd %%xmm1, %%xmm1");
        emit("ucomisd %%xmm1, %%xmm0");
    }
    emit("setne %%al");
    emit("setp %%dl");
    emit("orb %%dl, %%al");
    emit("movzbl %%al, %%eax");
}

static void cast(Type *from, Type *to) {
    if (to->kind == TY_VOID) return;
    if (from->kind == TY_ENUM) from = from->enum_base;
    if (to->kind == TY_ENUM) to = to->enum_base;
    if (to->kind == TY_BOOL) {
        if (is_flonum(from)) {
            float_to_bool(from);
            return;
        }
        extend(ty_bool);
        return;
    }
    if (is_flonum(from)) {
        if (from->kind == to->kind) return;
        if (to->kind == TY_FLOAT) {
            emit("cvtsd2ss %%xmm0, %%xmm0");
            return;
        }
        if (to->kind == TY_DOUBLE) {
            emit("cvtss2sd %%xmm0, %%xmm0");
            return;
        }
        const char *cv = from->kind == TY_FLOAT ? "cvttss2siq" : "cvttsd2siq";
        if (is_u64(to)) {
            /* values >= 2^63 need the subtract-and-flip trick */
            int l = new_label();
            if (from->kind == TY_FLOAT) {
                emit("movl $0x5f000000, %%eax");
                emit("movd %%eax, %%xmm1");
                emit("ucomiss %%xmm1, %%xmm0");
                emit("jae .L.f2u.%d", l);
                emit("cvttss2siq %%xmm0, %%rax");
                emit("jmp .L.f2ue.%d", l);
                sb_printf(out, ".L.f2u.%d:\n", l);
                emit("subss %%xmm1, %%xmm0");
                emit("cvttss2siq %%xmm0, %%rax");
                emit("btcq $63, %%rax");
            } else {
                emit("movabsq $0x43e0000000000000, %%rax");
                emit("movq %%rax, %%xmm1");
                emit("ucomisd %%xmm1, %%xmm0");
                emit("jae .L.f2u.%d", l);
                emit("cvttsd2siq %%xmm0, %%rax");
                emit("jmp .L.f2ue.%d", l);
                sb_printf(out, ".L.f2u.%d:\n", l);
                emit("subsd %%xmm1, %%xmm0");
                emit("cvttsd2siq %%xmm0, %%rax");
                emit("btcq $63, %%rax");
            }
            sb_printf(out, ".L.f2ue.%d:\n", l);
            return;
        }
        emit("%s %%xmm0, %%rax", cv);
        if (to->kind != TY_PTR && to->size < 8) extend(to);
        return;
    }
    /* from an integer or pointer */
    if (is_flonum(to)) {
        const char *cv = to->kind == TY_FLOAT ? "cvtsi2ssq" : "cvtsi2sdq";
        if (is_u64(from)) {
            int l = new_label();
            emit("testq %%rax, %%rax");
            emit("js .L.u2f.%d", l);
            emit("%s %%rax, %%xmm0", cv);
            emit("jmp .L.u2fe.%d", l);
            sb_printf(out, ".L.u2f.%d:\n", l);
            emit("movq %%rax, %%rdi");
            emit("andl $1, %%edi");
            emit("shrq $1, %%rax");
            emit("orq %%rdi, %%rax");
            emit("%s %%rax, %%xmm0", cv);
            emit(to->kind == TY_FLOAT ? "addss %%xmm0, %%xmm0" : "addsd %%xmm0, %%xmm0");
            sb_printf(out, ".L.u2fe.%d:\n", l);
            return;
        }
        emit("%s %%rax, %%xmm0", cv);
        return;
    }
    if (to->kind == TY_PTR || to->size == 8) return;
    if (from->kind == TY_PTR || from->kind == TY_ARRAY || from->kind == TY_FUNC) {
        extend(to);
        return;
    }
    if (to->size > from->size || (to->size == from->size && to->is_unsigned == from->is_unsigned)) {
        /* widening: canonical form already right unless signed -> unsigned */
        if (!from->is_unsigned && to->is_unsigned && from->kind != TY_BOOL) extend(to);
        return;
    }
    extend(to);
}

/* ---- struct classification (System V AMD64 ABI 3.2.3) --------------------------------- */
static void classify_walk(Type *t, int off, ArgClass cls[2]) {
    if (t->kind == TY_STRUCT || t->kind == TY_UNION) {
        for (Member *m = t->members; m; m = m->next) {
            if (m->is_bitfield) {
                if (m->bit_width == 0) continue;
                int first = off + m->offset + m->bit_offset / 8;
                int last = off + m->offset + (m->bit_offset + m->bit_width - 1) / 8;
                cls[first / 8] = ARG_INT;
                cls[last / 8] = ARG_INT;
                continue;
            }
            classify_walk(m->ty, off + m->offset, cls);
        }
        return;
    }
    if (t->kind == TY_ARRAY) {
        for (int i = 0; i < t->array_len; i++) classify_walk(t->base, off + i * t->base->size, cls);
        return;
    }
    if (t->kind == TY_FLOAT || t->kind == TY_DOUBLE) return;
    if (off / 8 < 2) cls[off / 8] = ARG_INT;
}

/* a member of a packed struct not at its natural alignment forces memory class */
static int has_unaligned(Type *t, int off) {
    if (t->kind == TY_ARRAY) return has_unaligned(t->base, off);
    if (t->kind != TY_STRUCT && t->kind != TY_UNION) return off % (t->align ? t->align : 1) != 0;
    for (Member *m = t->members; m; m = m->next) {
        if (m->is_bitfield) continue;
        Type *mt = m->ty;
        int nat = mt->kind == TY_STRUCT || mt->kind == TY_UNION ? 1 : mt->kind == TY_ARRAY ? mt->base->align : mt->align;
        if ((off + m->offset) % (nat ? nat : 1)) return 1;
        if ((mt->kind == TY_STRUCT || mt->kind == TY_UNION || mt->kind == TY_ARRAY) && has_unaligned(mt, off + m->offset)) return 1;
    }
    return 0;
}

void classify_struct(Type *t, ArgClass cls[2]) {
    if (t->size > 16 || t->size == 0 || (t->is_packed && has_unaligned(t, 0))) {
        cls[0] = cls[1] = ARG_MEM;
        return;
    }
    cls[0] = cls[1] = ARG_SSE;
    classify_walk(t, 0, cls);
}

static int eightbytes(Type *t) { return (t->size + 7) / 8; }

/* ---- expressions ---------------------------------------------------------------------- */
/* A symbol in an operand. A C identifier may start with '$', which AT&T syntax would
 * read as an immediate: such names are written in parentheses, as gcc does. */
static const char *sym(const char *name) {
    return name[0] == '$' ? aformat("(%s)", name) : name;
}

static char *var_addr(Obj *v) {
    if (v->is_local) return aformat("%d(%%rbp)", v->offset);
    return aformat("%s(%%rip)", sym(v->asm_name));
}

static void gen_addr(Node *n) {
    switch (n->kind) {
    case ND_VAR:
        if (n->var->is_local) emit("leaq %d(%%rbp), %%rax", n->var->offset);
        else emit("leaq %s(%%rip), %%rax", sym(n->var->asm_name));
        return;
    case ND_DEREF:
        gen_expr(n->lhs);
        return;
    case ND_COMMA:
        gen_expr(n->lhs);
        gen_addr(n->rhs);
        return;
    case ND_MEMBER:
        gen_addr(n->lhs);
        if (n->member->offset) emit("addq $%d, %%rax", n->member->offset);
        return;
    case ND_FUNCALL:
    case ND_ASSIGN:
    case ND_COND:
    case ND_STMT_EXPR:
    case ND_VA_ARG:
    case ND_CAST:
        if (n->ty->kind == TY_STRUCT || n->ty->kind == TY_UNION || n->ty->kind == TY_ARRAY) {
            gen_expr(n);
            return;
        }
        break;
    default:
        break;
    }
    error_tok(n->tok, "not an lvalue");
}

static void load_bitfield(Member *m) {
    switch (m->ty->size) {
    case 1: emit("movzbl (%%rax), %%eax"); break;
    case 2: emit("movzwl (%%rax), %%eax"); break;
    case 4: emit("movl (%%rax), %%eax"); break;
    default: emit("movq (%%rax), %%rax"); break;
    }
    int sh = 64 - m->bit_offset - m->bit_width;
    if (sh) emit("shlq $%d, %%rax", sh);
    Type *t = base_int(m->ty);
    if (64 - m->bit_width)
        emit(t->is_unsigned || t->kind == TY_BOOL ? "shrq $%d, %%rax" : "sarq $%d, %%rax", 64 - m->bit_width);
}

/* value in %rax, unit address in %rdi */
static void store_bitfield(Member *m) {
    uint64_t mask = m->bit_width == 64 ? ~0ull : (1ull << m->bit_width) - 1;
    int us = m->ty->size;
    emit("movq %%rax, %%r8");
    emit("movq %%rax, %%rdx");
    emit("movabsq $%llu, %%rcx", (unsigned long long)mask);
    emit("andq %%rcx, %%rdx");
    if (m->bit_offset) emit("shlq $%d, %%rdx", m->bit_offset);
    switch (us) {
    case 1: emit("movzbl (%%rdi), %%eax"); break;
    case 2: emit("movzwl (%%rdi), %%eax"); break;
    case 4: emit("movl (%%rdi), %%eax"); break;
    default: emit("movq (%%rdi), %%rax"); break;
    }
    emit("movabsq $%llu, %%rcx", (unsigned long long)~(mask << m->bit_offset));
    emit("andq %%rcx, %%rax");
    emit("orq %%rdx, %%rax");
    switch (us) {
    case 1: emit("movb %%al, (%%rdi)"); break;
    case 2: emit("movw %%ax, (%%rdi)"); break;
    case 4: emit("movl %%eax, (%%rdi)"); break;
    default: emit("movq %%rax, (%%rdi)"); break;
    }
    /* the value of the assignment: the stored bits, extended per the field's type */
    emit("movq %%r8, %%rax");
    if (64 - m->bit_width) {
        emit("shlq $%d, %%rax", 64 - m->bit_width);
        Type *t = base_int(m->ty);
        emit(t->is_unsigned || t->kind == TY_BOOL ? "shrq $%d, %%rax" : "sarq $%d, %%rax", 64 - m->bit_width);
    }
}

static int fits_imm32(int64_t v) { return v >= INT32_MIN && v <= INT32_MAX; }

static void load_imm(int64_t v) {
    if (v == 0) emit("xorl %%eax, %%eax");
    else if (v > 0 && v <= UINT32_MAX) emit("movl $%lld, %%eax", (long long)v);
    else if (fits_imm32(v)) emit("movq $%lld, %%rax", (long long)v);
    else emit("movabsq $%lld, %%rax", (long long)v);
}

/* Test the value of n (any scalar) against zero: leaves flags for "je = zero". */
static void gen_test(Node *n) {
    gen_expr(n);
    if (is_flonum(n->ty)) {
        float_to_bool(n->ty);
        emit("testl %%eax, %%eax");
        return;
    }
    emit("testq %%rax, %%rax");
}

static int simple_operand(Node *n);
static void load_simple_rdi(Node *n);

/* Evaluate condition n and jump to label `target` when it is false (when_true = 0) or
 * true (when_true = 1). Integer comparisons become cmp + jCC directly instead of
 * materializing 0/1 first. */
static void gen_branch(Node *n, const char *target, int when_true) {
    if ((n->kind == ND_EQ || n->kind == ND_NE || n->kind == ND_LT || n->kind == ND_LE) && !is_flonum(n->lhs->ty)) {
        if (simple_operand(n->rhs)) {
            gen_expr(n->lhs);
            load_simple_rdi(n->rhs);
        } else {
            gen_expr(n->rhs);
            push();
            gen_expr(n->lhs);
            pop("%rdi");
        }
        Type *ty = base_int(n->lhs->ty);
        int uns = ty->is_unsigned || ty->kind == TY_PTR;
        emit("cmpq %%rdi, %%rax");
        /* condition true -> cc; false -> inverse */
        const char *cc, *inv;
        switch (n->kind) {
        case ND_EQ: cc = "e"; inv = "ne"; break;
        case ND_NE: cc = "ne"; inv = "e"; break;
        case ND_LT: cc = uns ? "b" : "l"; inv = uns ? "ae" : "ge"; break;
        default: cc = uns ? "be" : "le"; inv = uns ? "a" : "g"; break;
        }
        emit("j%s %s", when_true ? cc : inv, target);
        return;
    }
    if (n->kind == ND_NOT) {
        gen_branch(n->lhs, target, !when_true);
        return;
    }
    gen_test(n);
    emit("%s %s", when_true ? "jne" : "je", target);
}

/* Is this an expression whose value can be loaded straight into %rdi without disturbing
 * %rax? (a constant or a simple variable): avoids a push/pop pair. */
static int simple_operand(Node *n) {
    if (n->kind == ND_NUM && is_integer(n->ty)) return 1;
    if (n->kind == ND_VAR && is_integer(n->ty) && n->ty->kind != TY_BOOL) return 1;
    if (n->kind == ND_VAR && n->ty->kind == TY_PTR) return 1;
    return 0;
}

static void load_simple_rdi(Node *n) {
    if (n->kind == ND_NUM) {
        int64_t v = n->val;
        if (v >= 0 && v <= UINT32_MAX) emit("movl $%lld, %%edi", (long long)v);
        else if (fits_imm32(v)) emit("movq $%lld, %%rdi", (long long)v);
        else emit("movabsq $%lld, %%rdi", (long long)v);
        return;
    }
    char *mem = var_addr(n->var);
    Type *ty = base_int(n->ty);
    switch (ty->kind == TY_PTR ? 8 : ty->size) {
    case 1: emit(ty->is_unsigned ? "movzbl %s, %%edi" : "movsbq %s, %%rdi", mem); return;
    case 2: emit(ty->is_unsigned ? "movzwl %s, %%edi" : "movswq %s, %%rdi", mem); return;
    case 4: emit(ty->is_unsigned ? "movl %s, %%edi" : "movslq %s, %%rdi", mem); return;
    default: emit("movq %s, %%rdi", mem); return;
    }
}

static void gen_funcall(Node *n);
static void gen_va_arg(Node *n);

static void gen_binary_float(Node *n) {
    gen_expr(n->rhs);
    pushf();
    gen_expr(n->lhs);
    popf(1);
    int sd = n->lhs->ty->kind == TY_DOUBLE;
    const char *sfx = sd ? "sd" : "ss";
    switch (n->kind) {
    case ND_ADD: emit("add%s %%xmm1, %%xmm0", sfx); return;
    case ND_SUB: emit("sub%s %%xmm1, %%xmm0", sfx); return;
    case ND_MUL: emit("mul%s %%xmm1, %%xmm0", sfx); return;
    case ND_DIV: emit("div%s %%xmm1, %%xmm0", sfx); return;
    case ND_EQ:
        emit("ucomi%s %%xmm1, %%xmm0", sfx);
        emit("sete %%al");
        emit("setnp %%dl");
        emit("andb %%dl, %%al");
        emit("movzbl %%al, %%eax");
        return;
    case ND_NE:
        emit("ucomi%s %%xmm1, %%xmm0", sfx);
        emit("setne %%al");
        emit("setp %%dl");
        emit("orb %%dl, %%al");
        emit("movzbl %%al, %%eax");
        return;
    case ND_LT:
        emit("ucomi%s %%xmm0, %%xmm1", sfx);
        emit("seta %%al");
        emit("movzbl %%al, %%eax");
        return;
    case ND_LE:
        emit("ucomi%s %%xmm0, %%xmm1", sfx);
        emit("setae %%al");
        emit("movzbl %%al, %%eax");
        return;
    default:
        error_tok(n->tok, "invalid floating-point operation");
    }
}

/* Integer binary operators. A chain such as a + b + c + ... is a left-deep tree; it is
 * evaluated iteratively along its left spine (bottom operand first, then each right
 * operand and operator in turn), so a 100 000-term expression does not need 100 000
 * nested calls. */
static int int_binop(Node *n) {
    switch (n->kind) {
    case ND_ADD: case ND_SUB: case ND_MUL: case ND_DIV: case ND_MOD: case ND_BITAND: case ND_BITOR:
    case ND_BITXOR: case ND_SHL: case ND_SHR: case ND_EQ: case ND_NE: case ND_LT: case ND_LE:
        return !is_flonum(n->lhs->ty);
    default:
        return 0;
    }
}

static void apply_binop(Node *n);

static void gen_binary(Node *n) {
    if (is_flonum(n->lhs->ty)) {
        gen_binary_float(n);
        return;
    }
    Node *small[64], **spine = small;
    int len = 0, cap = 64;
    for (Node *m = n; int_binop(m); m = m->lhs) {
        if (len == cap) {
            Node **ns = xmalloc(sizeof(Node *) * cap * 2);
            memcpy(ns, spine, sizeof(Node *) * len);
            if (spine != small) free(spine);
            spine = ns;
            cap *= 2;
        }
        spine[len++] = m;
    }
    gen_expr(spine[len - 1]->lhs);
    for (int i = len - 1; i >= 0; i--) {
        Node *m = spine[i];
        if (simple_operand(m->rhs)) {
            load_simple_rdi(m->rhs);
        } else {
            push();
            gen_expr(m->rhs);
            emit("movq %%rax, %%rdi");
            pop("%rax");
        }
        apply_binop(m);
    }
    if (spine != small) free(spine);
}

/* lhs in %rax, rhs in %rdi */
static void apply_binop(Node *n) {
    Type *ty = base_int(n->lhs->ty);
    int is64 = ty->size == 8 || ty->kind == TY_PTR;
    int uns = ty->is_unsigned || ty->kind == TY_PTR;
    const char *ax = is64 ? "%rax" : "%eax", *di = is64 ? "%rdi" : "%edi";
    char q = is64 ? 'q' : 'l';
    switch (n->kind) {
    case ND_ADD: emit("add%c %s, %s", q, di, ax); break;
    case ND_SUB: emit("sub%c %s, %s", q, di, ax); break;
    case ND_MUL: emit("imul%c %s, %s", q, di, ax); break;
    case ND_DIV:
    case ND_MOD:
        if (uns) {
            emit("xorl %%edx, %%edx");
            emit("div%c %s", q, di);
        } else {
            emit(is64 ? "cqto" : "cltd");
            emit("idiv%c %s", q, di);
        }
        if (n->kind == ND_MOD) emit("movq %%rdx, %%rax");
        break;
    case ND_BITAND: emit("andq %%rdi, %%rax"); return;
    case ND_BITOR: emit("orq %%rdi, %%rax"); return;
    case ND_BITXOR: emit("xorq %%rdi, %%rax"); return;
    case ND_SHL:
        emit("movl %%edi, %%ecx");
        emit("shl%c %%cl, %s", q, ax);
        break;
    case ND_SHR:
        emit("movl %%edi, %%ecx");
        emit(uns ? "shr%c %%cl, %s" : "sar%c %%cl, %s", q, ax);
        break;
    case ND_EQ: case ND_NE: case ND_LT: case ND_LE: {
        emit("cmpq %%rdi, %%rax");
        const char *cc;
        if (n->kind == ND_EQ) cc = "e";
        else if (n->kind == ND_NE) cc = "ne";
        else if (n->kind == ND_LT) cc = uns ? "b" : "l";
        else cc = uns ? "be" : "le";
        emit("set%s %%al", cc);
        emit("movzbl %%al, %%eax");
        return;
    }
    default:
        error_tok(n->tok, "invalid binary operation");
        return;
    }
    if (!is64) {
        if (uns) {
            if (n->kind == ND_MOD) emit("movl %%eax, %%eax");
        } else {
            emit("movslq %%eax, %%rax");
        }
    }
}

static void gen_expr(Node *n) {
    switch (n->kind) {
    case ND_NULL_EXPR:
        return;
    case ND_NUM:
        if (n->ty->kind == TY_FLOAT) {
            float f = (float)n->fval;
            uint32_t b;
            memcpy(&b, &f, 4);
            if (b == 0) emit("xorps %%xmm0, %%xmm0");
            else {
                emit("movl $%u, %%eax", b);
                emit("movd %%eax, %%xmm0");
            }
            return;
        }
        if (n->ty->kind == TY_DOUBLE) {
            uint64_t b;
            memcpy(&b, &n->fval, 8);
            if (b == 0) emit("xorpd %%xmm0, %%xmm0");
            else {
                emit("movabsq $%llu, %%rax", (unsigned long long)b);
                emit("movq %%rax, %%xmm0");
            }
            return;
        }
        load_imm(n->val);
        return;
    case ND_VAR:
        if (n->var->is_local && n->ty->kind != TY_ARRAY && n->ty->kind != TY_STRUCT && n->ty->kind != TY_UNION && n->ty->kind != TY_FUNC) {
            char buf[32];
            snprintf(buf, sizeof buf, "%d(%%rbp)", n->var->offset);
            load_mem(n->ty, buf);
            return;
        }
        if (!n->var->is_local && is_scalar(n->ty)) {
            load_mem(n->ty, aformat("%s(%%rip)", sym(n->var->asm_name)));
            return;
        }
        gen_addr(n);
        return;
    case ND_MEMBER:
        gen_addr(n);
        if (n->member->is_bitfield) load_bitfield(n->member);
        else load(n->ty);
        return;
    case ND_DEREF:
        gen_expr(n->lhs);
        load(n->ty);
        return;
    case ND_ADDR:
        gen_addr(n->lhs);
        return;
    case ND_ASSIGN: {
        Node *l = n->lhs;
        if (l->kind == ND_MEMBER && l->member->is_bitfield) {
            gen_addr(l);
            push();
            gen_expr(n->rhs);
            pop("%rdi");
            store_bitfield(l->member);
            return;
        }
        if (l->kind == ND_VAR && is_scalar(l->ty)) {
            gen_expr(n->rhs);
            store_to_mem(l->ty, var_addr(l->var));
            return;
        }
        gen_addr(l);
        push();
        gen_expr(n->rhs);
        pop("%rdi");
        store(l->ty);
        return;
    }
    case ND_STMT_EXPR:
        for (Node *s = n->body; s; s = s->next) gen_stmt(s);
        return;
    case ND_COMMA: {
        /* left-deep comma lists (e.g. a local's initializer) iteratively */
        Node *small[64], **spine = small;
        int len = 0, cap = 64;
        Node *m = n;
        for (; m->kind == ND_COMMA; m = m->lhs) {
            if (len == cap) {
                Node **ns = xmalloc(sizeof(Node *) * cap * 2);
                memcpy(ns, spine, sizeof(Node *) * len);
                if (spine != small) free(spine);
                spine = ns;
                cap *= 2;
            }
            spine[len++] = m;
        }
        gen_expr(m);
        for (int i = len - 1; i >= 0; i--) gen_expr(spine[i]->rhs);
        if (spine != small) free(spine);
        return;
    }
    case ND_CAST:
        gen_expr(n->lhs);
        cast(n->lhs->ty, n->ty);
        return;
    case ND_MEMZERO: {
        int size = n->var->ty->size, off = n->var->offset;
        if (size <= 128) {
            int i = 0;
            for (; i + 8 <= size; i += 8) emit("movq $0, %d(%%rbp)", off + i);
            for (; i + 4 <= size; i += 4) emit("movl $0, %d(%%rbp)", off + i);
            for (; i < size; i++) emit("movb $0, %d(%%rbp)", off + i);
            return;
        }
        emit("leaq %d(%%rbp), %%rdi", off);
        emit("movl $%d, %%ecx", size);
        emit("xorl %%eax, %%eax");
        emit("rep stosb");
        return;
    }
    case ND_COND: {
        int l = new_label();
        gen_branch(n->cond, aformat(".L.else.%d", l), 0);
        gen_expr(n->then);
        emit("jmp .L.end.%d", l);
        sb_printf(out, ".L.else.%d:\n", l);
        gen_expr(n->els);
        sb_printf(out, ".L.end.%d:\n", l);
        return;
    }
    case ND_NOT:
        gen_test(n->lhs);
        emit("sete %%al");
        emit("movzbl %%al, %%eax");
        return;
    case ND_BITNOT:
        gen_expr(n->lhs);
        emit("notq %%rax");
        if (base_int(n->ty)->size == 4 && n->ty->is_unsigned) emit("movl %%eax, %%eax");
        return;
    case ND_NEG:
        gen_expr(n->lhs);
        if (n->ty->kind == TY_FLOAT) {
            emit("movd %%xmm0, %%eax");
            emit("xorl $0x80000000, %%eax");
            emit("movd %%eax, %%xmm0");
            return;
        }
        if (n->ty->kind == TY_DOUBLE) {
            emit("movq %%xmm0, %%rax");
            emit("btcq $63, %%rax");
            emit("movq %%rax, %%xmm0");
            return;
        }
        if (base_int(n->ty)->size == 8) emit("negq %%rax");
        else {
            emit("negl %%eax");
            if (!n->ty->is_unsigned) emit("movslq %%eax, %%rax");
        }
        return;
    case ND_LOGAND: {
        int l = new_label();
        char *f = aformat(".L.false.%d", l);
        gen_branch(n->lhs, f, 0);
        gen_branch(n->rhs, f, 0);
        emit("movl $1, %%eax");
        emit("jmp .L.end.%d", l);
        sb_printf(out, ".L.false.%d:\n", l);
        emit("xorl %%eax, %%eax");
        sb_printf(out, ".L.end.%d:\n", l);
        return;
    }
    case ND_LOGOR: {
        int l = new_label();
        char *t = aformat(".L.true.%d", l);
        gen_branch(n->lhs, t, 1);
        gen_branch(n->rhs, t, 1);
        emit("xorl %%eax, %%eax");
        emit("jmp .L.end.%d", l);
        sb_printf(out, ".L.true.%d:\n", l);
        emit("movl $1, %%eax");
        sb_printf(out, ".L.end.%d:\n", l);
        return;
    }
    case ND_FUNCALL:
        gen_funcall(n);
        return;
    case ND_VA_START: {
        gen_expr(n->lhs);
        emit("movl $%d, (%%rax)", va_gp * 8);
        emit("movl $%d, 4(%%rax)", 48 + va_fp * 16);
        emit("leaq %d(%%rbp), %%rdx", 16 + va_stack);
        emit("movq %%rdx, 8(%%rax)");
        emit("leaq %d(%%rbp), %%rdx", cur_fn->va_area->offset);
        emit("movq %%rdx, 16(%%rax)");
        return;
    }
    case ND_VA_COPY:
        gen_expr(n->rhs);
        push();
        gen_expr(n->lhs);
        pop("%rsi");
        for (int i = 0; i < 24; i += 8) {
            emit("movq %d(%%rsi), %%rdx", i);
            emit("movq %%rdx, %d(%%rax)", i);
        }
        return;
    case ND_VA_ARG:
        gen_va_arg(n);
        return;
    case ND_BUILTIN: {
        if (n->builtin == BI_TRAP) {
            emit("ud2");
            return;
        }
        gen_expr(n->lhs);
        int f = n->lhs->ty->kind == TY_FLOAT;
        switch (n->builtin) {
        case BI_BSWAP16:
            emit("rolw $8, %%ax");
            emit("movzwl %%ax, %%eax");
            return;
        case BI_BSWAP32: emit("bswapl %%eax"); return;
        case BI_BSWAP64: emit("bswapq %%rax"); return;
        case BI_CLZ:
            emit("bsrl %%eax, %%eax");
            emit("xorl $31, %%eax");
            return;
        case BI_CLZL:
            emit("bsrq %%rax, %%rax");
            emit("xorl $63, %%eax");
            return;
        case BI_CTZ: emit("bsfl %%eax, %%eax"); return;
        case BI_CTZL: emit("bsfq %%rax, %%rax"); return;
        case BI_POPCOUNT: {
            int l = new_label();
            emit("movq %%rax, %%rdi");
            emit("xorl %%eax, %%eax");
            sb_printf(out, ".L.pop.%d:\n", l);
            emit("testq %%rdi, %%rdi");
            emit("je .L.pope.%d", l);
            emit("leaq -1(%%rdi), %%rdx");
            emit("andq %%rdx, %%rdi");
            emit("incl %%eax");
            emit("jmp .L.pop.%d", l);
            sb_printf(out, ".L.pope.%d:\n", l);
            return;
        }
        case BI_ISNAN:
            emit(f ? "ucomiss %%xmm0, %%xmm0" : "ucomisd %%xmm0, %%xmm0");
            emit("setp %%al");
            emit("movzbl %%al, %%eax");
            return;
        case BI_SIGNBIT:
            if (f) {
                emit("movd %%xmm0, %%eax");
                emit("shrl $31, %%eax");
            } else {
                emit("movq %%xmm0, %%rax");
                emit("shrq $63, %%rax");
            }
            return;
        case BI_ISINF:
        case BI_ISFINITE:
            if (f) {
                emit("movd %%xmm0, %%eax");
                emit("shll $1, %%eax");
                emit("cmpl $0xff000000, %%eax");
            } else {
                emit("movq %%xmm0, %%rax");
                emit("shlq $1, %%rax");
                emit("movabsq $0xffe0000000000000, %%rdx");
                emit("cmpq %%rdx, %%rax");
            }
            emit(n->builtin == BI_ISINF ? "sete %%al" : "setb %%al");
            emit("movzbl %%al, %%eax");
            return;
        }
        return;
    }
    case ND_GOTO_EXPR:
    case ND_LABEL_VAL:
        error_tok(n->tok, "computed goto is not supported");
        return;
    default:
        break;
    }
    gen_binary(n);
}

/* va_arg(ap, T): leaves the address of the next argument in %rax. */
static void gen_va_arg(Node *n) {
    Type *ty = n->ty->base;
    gen_expr(n->lhs);
    emit("movq %%rax, %%rcx");
    int l = new_label();
    if (ty->kind == TY_STRUCT || ty->kind == TY_UNION) {
        ArgClass cls[2];
        classify_struct(ty, cls);
        int neb = eightbytes(ty);
        if (cls[0] != ARG_MEM) {
            int ngp = 0, nfp = 0;
            for (int i = 0; i < neb; i++) {
                if (cls[i] == ARG_INT) ngp++;
                else nfp++;
            }
            /* enough registers left? */
            if (ngp) {
                emit("cmpl $%d, (%%rcx)", 48 - ngp * 8);
                emit("ja .L.va_mem.%d", l);
            }
            if (nfp) {
                emit("cmpl $%d, 4(%%rcx)", 176 - nfp * 16);
                emit("ja .L.va_mem.%d", l);
            }
            /* copy the eightbytes from the register save area into the temporary */
            Obj *tmp = n->var;
            for (int i = 0; i < neb; i++) {
                int sz = ty->size - i * 8 < 8 ? ty->size - i * 8 : 8;
                if (cls[i] == ARG_INT) {
                    emit("movl (%%rcx), %%eax");
                    emit("addq 16(%%rcx), %%rax");
                    emit("addl $8, (%%rcx)");
                } else {
                    emit("movl 4(%%rcx), %%eax");
                    emit("addq 16(%%rcx), %%rax");
                    emit("addl $16, 4(%%rcx)");
                }
                load_bytes(&R_DX, "%rax", 0, sz);
                store_bytes(&R_DX, "%rbp", tmp->offset + i * 8, sz);
            }
            emit("leaq %d(%%rbp), %%rax", tmp->offset);
            emit("jmp .L.va_end.%d", l);
        }
        sb_printf(out, ".L.va_mem.%d:\n", l);
        emit("movq 8(%%rcx), %%rax");
        emit("leaq %d(%%rax), %%rdx", (int)align_to(ty->size, 8));
        emit("movq %%rdx, 8(%%rcx)");
        sb_printf(out, ".L.va_end.%d:\n", l);
        return;
    }
    if (is_flonum(ty)) {
        emit("cmpl $160, 4(%%rcx)");
        emit("ja .L.va_mem.%d", l);
        emit("movl 4(%%rcx), %%eax");
        emit("addq 16(%%rcx), %%rax");
        emit("addl $16, 4(%%rcx)");
        emit("jmp .L.va_end.%d", l);
    } else {
        emit("cmpl $40, (%%rcx)");
        emit("ja .L.va_mem.%d", l);
        emit("movl (%%rcx), %%eax");
        emit("addq 16(%%rcx), %%rax");
        emit("addl $8, (%%rcx)");
        emit("jmp .L.va_end.%d", l);
    }
    sb_printf(out, ".L.va_mem.%d:\n", l);
    emit("movq 8(%%rcx), %%rax");
    emit("leaq 8(%%rax), %%rdx");
    emit("movq %%rdx, 8(%%rcx)");
    sb_printf(out, ".L.va_end.%d:\n", l);
}

/* ---- calls ---------------------------------------------------------------------------- */
typedef struct {
    int on_stack;
    int gp[2], fp[2];       /* registers for each eightbyte (-1 none) */
    ArgClass cls[2];
    int neb;
} ArgLoc;

static void gen_funcall(Node *n) {
    Type *fty = n->func_ty;
    Type *rty = fty->base;
    int nargs = 0;
    for (Node *a = n->args; a; a = a->next) nargs++;
    Node **args = aalloc(sizeof(Node *) * (nargs ? nargs : 1));
    ArgLoc *loc = aalloc(sizeof(ArgLoc) * (nargs ? nargs : 1));
    int i = 0;
    for (Node *a = n->args; a; a = a->next) args[i++] = a;

    int ret_in_mem = 0;
    ArgClass rcls[2] = {ARG_INT, ARG_INT};
    if (rty->kind == TY_STRUCT || rty->kind == TY_UNION) {
        classify_struct(rty, rcls);
        ret_in_mem = rcls[0] == ARG_MEM;
    }
    int gp = ret_in_mem ? 1 : 0, fp = 0, stack = 0;
    for (i = 0; i < nargs; i++) {
        Type *t = args[i]->ty;
        ArgLoc *L = &loc[i];
        L->gp[0] = L->gp[1] = L->fp[0] = L->fp[1] = -1;
        if (t->kind == TY_STRUCT || t->kind == TY_UNION) {
            classify_struct(t, L->cls);
            L->neb = eightbytes(t);
            int ngp = 0, nfp = 0;
            if (L->cls[0] != ARG_MEM)
                for (int k = 0; k < L->neb; k++) {
                    if (L->cls[k] == ARG_INT) ngp++;
                    else nfp++;
                }
            if (L->cls[0] == ARG_MEM || gp + ngp > 6 || fp + nfp > 8) {
                L->on_stack = 1;
                stack += (int)align_to(t->size, 8);
                continue;
            }
            for (int k = 0; k < L->neb; k++) {
                if (L->cls[k] == ARG_INT) L->gp[k] = gp++;
                else L->fp[k] = fp++;
            }
            continue;
        }
        L->neb = 1;
        if (is_flonum(t)) {
            L->cls[0] = ARG_SSE;
            if (fp < 8) L->fp[0] = fp++;
            else {
                L->on_stack = 1;
                stack += 8;
            }
        } else {
            L->cls[0] = ARG_INT;
            if (gp < 6) L->gp[0] = gp++;
            else {
                L->on_stack = 1;
                stack += 8;
            }
        }
    }
    int pad = ((depth * 8 + stack) % 16) != 0;
    if (pad) {
        emit("subq $8, %%rsp");
        depth++;
    }
    /* stack arguments, last first, so the first one ends up at the lowest address */
    for (i = nargs - 1; i >= 0; i--) {
        if (!loc[i].on_stack) continue;
        Type *t = args[i]->ty;
        gen_expr(args[i]);
        if (t->kind == TY_STRUCT || t->kind == TY_UNION) {
            int sz = (int)align_to(t->size, 8);
            emit("subq $%d, %%rsp", sz);
            depth += sz / 8;
            emit("movq %%rsp, %%rdi");
            copy_struct(t->size);
        } else if (is_flonum(t)) {
            pushf();
        } else {
            push();
        }
    }
    /* register arguments, last first; popped in order below */
    for (i = nargs - 1; i >= 0; i--) {
        if (loc[i].on_stack) continue;
        Type *t = args[i]->ty;
        gen_expr(args[i]);
        if (t->kind == TY_STRUCT || t->kind == TY_UNION) {
            for (int k = loc[i].neb - 1; k >= 0; k--) {
                int sz = t->size - k * 8 < 8 ? t->size - k * 8 : 8;
                load_bytes(&R_DX, "%rax", k * 8, sz);
                emit("push %%rdx");
                depth++;
            }
        } else if (is_flonum(t)) {
            pushf();
        } else {
            push();
        }
    }
    /* the callee */
    Node *f = n->lhs;
    int direct = f->kind == ND_ADDR && f->lhs->kind == ND_VAR && f->lhs->var->is_function;
    if (!direct) {
        gen_expr(f);
        emit("movq %%rax, %%r11");
    }
    for (i = 0; i < nargs; i++) {
        if (loc[i].on_stack) continue;
        for (int k = 0; k < loc[i].neb; k++) {
            if (loc[i].gp[k] >= 0) pop(argreg64[loc[i].gp[k]]);
            else popf(loc[i].fp[k]);
        }
    }
    if (ret_in_mem) emit("leaq %d(%%rbp), %%rdi", n->ret_buf->offset);
    if (fp) emit("movl $%d, %%eax", fp);
    else emit("xorl %%eax, %%eax");
    if (direct) emit("call %s", sym(f->lhs->var->asm_name));
    else emit("call *%%r11");
    int cleanup = stack + pad * 8;
    if (cleanup) emit("addq $%d, %%rsp", cleanup);
    depth -= cleanup / 8;
    /* the result */
    if (rty->kind == TY_STRUCT || rty->kind == TY_UNION) {
        if (!ret_in_mem) {
            int neb = eightbytes(rty);
            int gi = 0, fi = 0;
            for (int k = 0; k < neb; k++) {
                int sz = rty->size - k * 8 < 8 ? rty->size - k * 8 : 8;
                int off = n->ret_buf->offset + k * 8;
                if (rcls[k] == ARG_INT) {
                    store_bytes(gi++ == 0 ? &R_AX : &R_DX, "%rbp", off, sz);
                } else {
                    if (sz == 4) emit("movss %%xmm%d, %d(%%rbp)", fi, off);
                    else emit("movsd %%xmm%d, %d(%%rbp)", fi, off);
                    fi++;
                }
            }
        }
        emit("leaq %d(%%rbp), %%rax", n->ret_buf->offset);
        return;
    }
    if (is_integer(rty)) {
        Type *b = base_int(rty);
        if (b->size < 8 || b->kind == TY_BOOL) {
            if (b->kind == TY_BOOL) emit("movzbl %%al, %%eax");
            else extend(b);
        }
    }
}

/* ---- statements ---------------------------------------------------------------------- */
static void gen_stmt(Node *n) {
    if (gen_comments && n->tok && n->tok->file && n->kind != ND_BLOCK)
        sb_printf(out, "# %s:%d\n", n->tok->file->display, n->tok->line + n->tok->file->line_delta);
    switch (n->kind) {
    case ND_IF: {
        /* an else-if chain is generated in a loop, with one end label */
        int end = new_label();
        for (;;) {
            int l = new_label();
            gen_branch(n->cond, aformat(".L.else.%d", l), 0);
            gen_stmt(n->then);
            if (n->els) emit("jmp .L.end.%d", end);
            sb_printf(out, ".L.else.%d:\n", l);
            if (n->els && n->els->kind == ND_IF) {
                n = n->els;
                continue;
            }
            if (n->els) gen_stmt(n->els);
            break;
        }
        sb_printf(out, ".L.end.%d:\n", end);
        return;
    }
    case ND_FOR: {
        int l = new_label();
        if (n->init) gen_stmt(n->init);
        sb_printf(out, ".L.begin.%d:\n", l);
        if (n->cond) gen_branch(n->cond, n->brk_label, 0);
        gen_stmt(n->then);
        sb_printf(out, "%s:\n", n->cont_label);
        if (n->inc) gen_expr(n->inc);
        emit("jmp .L.begin.%d", l);
        sb_printf(out, "%s:\n", n->brk_label);
        return;
    }
    case ND_DO: {
        int l = new_label();
        sb_printf(out, ".L.begin.%d:\n", l);
        gen_stmt(n->then);
        sb_printf(out, "%s:\n", n->cont_label);
        gen_branch(n->cond, aformat(".L.begin.%d", l), 1);
        sb_printf(out, "%s:\n", n->brk_label);
        return;
    }
    case ND_SWITCH: {
        gen_expr(n->cond);
        for (Node *c = n->case_next; c; c = c->case_next) {
            if (c->case_lo == c->case_hi) {
                if (fits_imm32(c->case_lo)) emit("cmpq $%lld, %%rax", (long long)c->case_lo);
                else {
                    emit("movabsq $%lld, %%rdx", (long long)c->case_lo);
                    emit("cmpq %%rdx, %%rax");
                }
                emit("je %s", c->label);
            } else {
                emit("movq %%rax, %%rdi");
                emit("movabsq $%lld, %%rdx", (long long)c->case_lo);
                emit("subq %%rdx, %%rdi");
                emit("movabsq $%lld, %%rdx", (long long)(c->case_hi - c->case_lo));
                emit("cmpq %%rdx, %%rdi");
                emit("jbe %s", c->label);
            }
        }
        if (n->default_case) emit("jmp %s", n->default_case->label);
        else emit("jmp %s", n->brk_label);
        gen_stmt(n->then);
        sb_printf(out, "%s:\n", n->brk_label);
        return;
    }
    case ND_CASE:
        sb_printf(out, "%s:\n", n->label);
        gen_stmt(n->lhs);
        return;
    case ND_BLOCK:
        for (Node *s = n->body; s; s = s->next) gen_stmt(s);
        return;
    case ND_GOTO:
        emit("jmp %s", n->unique_label);
        return;
    case ND_BREAK:
    case ND_CONTINUE:
        emit("jmp %s", n->unique_label);
        return;
    case ND_GOTO_EXPR:
        gen_expr(n->lhs);
        emit("jmp *%%rax");
        return;
    case ND_LABEL:
        sb_printf(out, "%s:\n", n->unique_label);
        gen_stmt(n->lhs);
        return;
    case ND_RETURN:
        if (n->lhs) {
            gen_expr(n->lhs);
            Type *ty = n->lhs->ty;
            if (ty->kind == TY_STRUCT || ty->kind == TY_UNION) {
                ArgClass cls[2];
                classify_struct(ty, cls);
                if (cls[0] == ARG_MEM) {
                    emit("movq %d(%%rbp), %%rdi", cur_fn->ret_ptr->offset);
                    copy_struct(ty->size);
                } else {
                    emit("movq %%rax, %%rsi");
                    int gi = 0, fi = 0;
                    for (int k = 0; k < eightbytes(ty); k++) {
                        int sz = ty->size - k * 8 < 8 ? ty->size - k * 8 : 8;
                        if (cls[k] == ARG_INT) {
                            load_bytes(gi++ == 0 ? &R_AX : &R_DX, "%rsi", k * 8, sz);
                        } else {
                            if (sz == 4) emit("movss %d(%%rsi), %%xmm%d", k * 8, fi);
                            else emit("movsd %d(%%rsi), %%xmm%d", k * 8, fi);
                            fi++;
                        }
                    }
                }
            }
        }
        emit("jmp .L.return.%s", cur_fn->asm_name);
        return;
    case ND_EXPR_STMT:
        gen_expr(n->lhs);
        return;
    default:
        gen_expr(n);
        return;
    }
}

/* ---- functions ---------------------------------------------------------------------------- */
/* Does fn return its (struct) value through a hidden pointer in %rdi? */
static int ret_in_memory(Obj *fn) {
    if (!fn->ret_ptr) return 0;
    ArgClass cls[2];
    classify_struct(fn->ty->base, cls);
    return cls[0] == ARG_MEM;
}

/* Decide where each parameter arrives; give register parameters and locals stack slots. */
static void assign_offsets(Obj *fn) {
    int gp = ret_in_memory(fn) ? 1 : 0, fp = 0, stack = 16;
    for (int i = 0; i < fn->nparams; i++) {
        Obj *p = fn->params[i];
        Type *t = p->ty;
        int on_stack = 0;
        if (t->kind == TY_STRUCT || t->kind == TY_UNION) {
            ArgClass cls[2];
            classify_struct(t, cls);
            int ngp = 0, nfp = 0;
            if (cls[0] != ARG_MEM)
                for (int k = 0; k < eightbytes(t); k++) {
                    if (cls[k] == ARG_INT) ngp++;
                    else nfp++;
                }
            if (cls[0] == ARG_MEM || gp + ngp > 6 || fp + nfp > 8) on_stack = 1;
            else {
                gp += ngp;
                fp += nfp;
            }
        } else if (is_flonum(t)) {
            if (fp < 8) fp++;
            else on_stack = 1;
        } else {
            if (gp < 6) gp++;
            else on_stack = 1;
        }
        if (on_stack) {
            p->offset = stack;
            p->is_param = 2;     /* lives in the caller's frame */
            stack += (int)align_to(t->size, 8);
        }
    }
    va_gp = gp;
    va_fp = fp;
    va_stack = stack - 16;
    int off = 0;
    for (Obj *v = fn->locals; v; v = v->next) {
        if (v->is_param == 2) continue;
        int align = v->align > v->ty->align ? v->align : v->ty->align;
        if (align > 16) align = 16;
        if (align < 1) align = 1;
        int size = v->ty->size > 0 ? v->ty->size : 1;
        off = (int)align_to(off + size, align);
        v->offset = -off;
    }
    fn->stack_size = (int)align_to(off, 16);
}

static void store_params(Obj *fn) {
    int gp = 0, fp = 0;
    if (ret_in_memory(fn)) emit("movq %s, %d(%%rbp)", argreg64[gp++], fn->ret_ptr->offset);
    for (int i = 0; i < fn->nparams; i++) {
        Obj *p = fn->params[i];
        Type *t = p->ty;
        if (p->is_param == 2) continue;
        if (t->kind == TY_STRUCT || t->kind == TY_UNION) {
            ArgClass cls[2];
            classify_struct(t, cls);
            for (int k = 0; k < eightbytes(t); k++) {
                int sz = t->size - k * 8 < 8 ? t->size - k * 8 : 8;
                if (cls[k] == ARG_INT) store_bytes(argregs[gp++], "%rbp", p->offset + k * 8, sz);
                else {
                    if (sz == 4) emit("movss %%xmm%d, %d(%%rbp)", fp, p->offset + k * 8);
                    else emit("movsd %%xmm%d, %d(%%rbp)", fp, p->offset + k * 8);
                    fp++;
                }
            }
            continue;
        }
        if (is_flonum(t)) {
            emit(t->kind == TY_FLOAT ? "movss %%xmm%d, %d(%%rbp)" : "movsd %%xmm%d, %d(%%rbp)", fp++, p->offset);
            continue;
        }
        int sz = base_int(t)->size;
        if (t->kind == TY_PTR) sz = 8;
        store_bytes(argregs[gp++], "%rbp", p->offset, sz);
    }
    if (fn->va_area) {
        int o = fn->va_area->offset;
        for (int k = 0; k < 6; k++) emit("movq %s, %d(%%rbp)", argreg64[k], o + k * 8);
        for (int k = 0; k < 8; k++) emit("movsd %%xmm%d, %d(%%rbp)", k, o + 48 + k * 16);
    }
}

static void gen_function(Obj *fn) {
    cur_fn = fn;
    assign_offsets(fn);
    sb_puts(out, "\t.text\n");
    if (!fn->is_static && !fn->is_inline) sb_printf(out, "\t.globl %s\n", fn->asm_name);
    sb_printf(out, "\t.type %s, @function\n", fn->asm_name);
    sb_printf(out, "%s:\n", fn->asm_name);
    emit("push %%rbp");
    emit("movq %%rsp, %%rbp");
    if (fn->stack_size) emit("subq $%d, %%rsp", fn->stack_size);
    depth = 0;
    store_params(fn);
    gen_stmt(fn->body);
    if (depth != 0) error_tok(fn->tok, "internal error: stack depth %d at end of function", depth);
    /* C99: reaching the } of main returns 0 */
    if (!strcmp(fn->name, "main")) emit("xorl %%eax, %%eax");
    sb_printf(out, ".L.return.%s:\n", fn->asm_name);
    emit("leave");
    emit("ret");
    sb_printf(out, "\t.size %s, .-%s\n", fn->asm_name, fn->asm_name);
}

/* ---- data -------------------------------------------------------------------------------- */
static void emit_data(Obj *v) {
    int align = v->align > v->ty->align ? v->align : v->ty->align;
    if (v->ty->kind == TY_ARRAY && v->ty->size >= 16 && align < 16) align = 16;  /* as gcc */
    int size = v->ty->size;
    if (!v->init_data) {
        if (opt_fcommon && !v->is_static) {
            sb_printf(out, "\t.comm %s, %d, %d\n", v->asm_name, size, align);
            return;
        }
        sb_puts(out, "\t.bss\n");
        if (!v->is_static) sb_printf(out, "\t.globl %s\n", v->asm_name);
        sb_printf(out, "\t.align %d\n\t.type %s, @object\n\t.size %s, %d\n%s:\n\t.zero %d\n", align,
                  v->asm_name, v->asm_name, size, v->asm_name, size > 0 ? size : 1);
        return;
    }
    sb_puts(out, v->is_string_lit ? "\t.section .rodata\n" : "\t.data\n");
    if (!v->is_static) sb_printf(out, "\t.globl %s\n", v->asm_name);
    sb_printf(out, "\t.align %d\n", align);
    if (!v->is_string_lit) sb_printf(out, "\t.type %s, @object\n\t.size %s, %d\n", v->asm_name, v->asm_name, size);
    sb_printf(out, "%s:\n", v->asm_name);
    Reloc *r = v->rel;
    int pos = 0;
    while (pos < size) {
        if (r && r->offset == pos) {
            if (r->addend) sb_printf(out, "\t.quad %s%+lld\n", sym(r->label), (long long)r->addend);
            else sb_printf(out, "\t.quad %s\n", sym(r->label));
            r = r->next;
            pos += 8;
            continue;
        }
        int end = r ? r->offset : size;
        /* runs of zeros as .zero, other bytes as .byte lines */
        int z = pos;
        while (z < end && v->init_data[z] == 0) z++;
        if (z - pos >= 8 || z == end) {
            if (z > pos) sb_printf(out, "\t.zero %d\n", z - pos);
            pos = z;
            continue;
        }
        sb_puts(out, "\t.byte ");
        int n = 0;
        while (pos < end && n < 16) {
            if (n) sb_putc(out, ',');
            sb_printf(out, "%d", (unsigned char)v->init_data[pos]);
            pos++;
            n++;
            if (pos + 8 <= end) {
                int k = 0;
                while (k < 8 && v->init_data[pos + k] == 0) k++;
                if (k == 8) break;
            }
        }
        sb_putc(out, '\n');
    }
}

void codegen(Obj *prog, StrBuf *o, const char *srcname) {
    out = o;
    label_no = 0;
    sb_printf(out, "\t.file \"%s\"\n", srcname);
    for (Obj *v = prog; v; v = v->next) {
        if (v->is_function) {
            if (!v->is_definition) continue;
            if ((v->is_static || v->is_inline) && v->is_inline && !v->is_referenced) continue;
            gen_function(v);
            continue;
        }
        if (v->is_extern && !v->init_data) continue;
        if (!v->is_definition && !v->is_tentative) continue;
        emit_data(v);
    }
    sb_puts(out, "\t.section .note.GNU-stack,\"\",@progbits\n");
}
