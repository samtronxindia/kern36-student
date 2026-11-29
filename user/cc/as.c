/* as.c - an x86-64 assembler: AT&T syntax -> ELF64 relocatable object.
 *
 * One pass over the source. Every instruction is encoded immediately with a fixed size
 * (branches always use 32-bit displacements, memory displacements and immediates that
 * mention a symbol always use 32 bits), so label addresses never move; references to
 * labels are recorded as "fixups" and patched at the end. A fixup whose target is in the
 * same section and is PC-relative is resolved here; everything else becomes an ELF
 * relocation (R_X86_64_PC32/PLT32 for RIP-relative and branch targets, R_X86_64_64/32/32S
 * for absolute addresses). ".L" labels are assembler-local: relocations against them
 * use the section symbol plus an addend, and they do not appear in the symbol table.
 *
 * Supported: the general-purpose integer instructions (mov, movabs, movzx/movsx forms,
 * lea, add/or/adc/sbb/and/sub/xor/cmp, test, inc/dec/neg/not/mul/imul/div/idiv,
 * shifts and rotates, bt*, push/pop, xchg, setCC, cmovCC, jCC, jmp, call, ret, leave,
 * cltq/cqto/cltd/cwtl, string instructions with rep, syscall, nop, hlt, ud2, int3),
 * the scalar SSE instructions a C compiler needs (movss/movsd/movd/movq/movaps,
 * arithmetic, ucomis/comis, conversions, bitwise ps/pd, sqrt) and the directives
 * .text .data .bss .section .previous .globl .local .weak .hidden .type .size .align
 * .p2align .balign .byte .short .word .value .long .int .quad .ascii .asciz .string
 * .zero .skip .space .fill .comm .lcomm .set .equ .file .ident .float .double, with
 * .cfi_* and .loc ignored. */
#include "cc.h"
#include "elf.h"
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

typedef struct Section Section;
typedef struct Sym Sym;

struct Section {
    char *name;
    uint32_t type;
    uint64_t flags;
    uint64_t align;
    uint64_t entsize;
    StrBuf data;
    uint64_t size;          /* NOBITS sections: size only */
    int index;              /* in the output section table */
    int symidx;             /* section symbol index */
    struct ARel *rels;
    int nrels, caprels;
};

struct Sym {
    char *name;
    Section *sec;           /* NULL: undefined (or ABS/COMMON, see below) */
    uint64_t value;
    uint64_t size;
    int defined;
    int is_abs;
    int is_common;
    int bind;               /* STB_LOCAL unless .globl/.weak */
    int global_decl, weak_decl, local_decl;
    int type;
    int used;               /* referenced by a relocation */
    int index;              /* in .symtab */
    int line;
    int is_set;             /* .set alias with expression */
};

typedef struct {
    Sym *add, *sub;
    int64_t c;
} Expr;

struct ARel {
    uint64_t off;
    Sym *sym;               /* NULL: section-relative (secsym set) */
    Section *secsym;
    int type;
    int64_t addend;
};

typedef struct {
    Section *sec;
    uint64_t off;
    int size;
    int pcrel;
    int is_call;
    int is_signed;          /* 32-bit field is sign-extended (32S) */
    int extra;              /* bytes after the field (for PC-relative operands) */
    Expr e;
    int line;
} Fixup;

typedef struct {
    const char *srcname;
    int line;
    int errors;
    Section **secs;
    int nsecs, capsecs;
    Section *cur, *prev;
    HashMap syms;
    Sym **symlist;
    int nsyms, capsyms;
    Fixup *fix;
    int nfix, capfix;
    int anon;
    int numlabel[10];       /* instances of numeric local labels 0: .. 9: */
} Asm;

static Asm *A;

static void as_error(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void as_error(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "%s:%d: error: ", A->srcname, A->line);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    A->errors++;
}

/* ---- sections and symbols ------------------------------------------------------------- */
static Section *find_section(const char *name) {
    for (int i = 0; i < A->nsecs; i++)
        if (!strcmp(A->secs[i]->name, name)) return A->secs[i];
    return NULL;
}

static Section *get_section(const char *name, uint32_t type, uint64_t flags) {
    Section *s = find_section(name);
    if (s) return s;
    s = xcalloc(1, sizeof *s);
    s->name = xstrdup(name);
    s->type = type;
    s->flags = flags;
    s->align = 1;
    if (A->nsecs == A->capsecs) {
        A->capsecs = A->capsecs ? A->capsecs * 2 : 8;
        A->secs = xrealloc(A->secs, sizeof(Section *) * A->capsecs);
    }
    A->secs[A->nsecs++] = s;
    return s;
}

static void default_section_kind(const char *name, uint32_t *type, uint64_t *flags) {
    *type = SHT_PROGBITS;
    *flags = SHF_ALLOC;
    if (!strncmp(name, ".text", 5)) *flags = SHF_ALLOC | SHF_EXECINSTR;
    else if (!strncmp(name, ".data", 5) || !strncmp(name, ".tdata", 6)) *flags = SHF_ALLOC | SHF_WRITE;
    else if (!strncmp(name, ".bss", 4) || !strncmp(name, ".tbss", 5)) {
        *type = SHT_NOBITS;
        *flags = SHF_ALLOC | SHF_WRITE;
    } else if (!strncmp(name, ".rodata", 7)) *flags = SHF_ALLOC;
    else if (!strcmp(name, ".init_array")) { *type = SHT_INIT_ARRAY; *flags = SHF_ALLOC | SHF_WRITE; }
    else if (!strcmp(name, ".fini_array")) { *type = SHT_FINI_ARRAY; *flags = SHF_ALLOC | SHF_WRITE; }
    else if (!strncmp(name, ".note", 5)) { *type = SHT_NOTE; *flags = 0; }
    else if (!strncmp(name, ".comment", 8) || !strncmp(name, ".debug", 6)) *flags = 0;
    if (!strcmp(name, ".note.GNU-stack")) { *type = SHT_PROGBITS; *flags = 0; }
}

static Sym *get_sym(const char *name) {
    Sym *s = hm_get(&A->syms, name, (int)strlen(name));
    if (s) return s;
    s = xcalloc(1, sizeof *s);
    s->name = xstrdup(name);
    s->bind = STB_LOCAL;
    hm_put(&A->syms, s->name, (int)strlen(s->name), s);
    if (A->nsyms == A->capsyms) {
        A->capsyms = A->capsyms ? A->capsyms * 2 : 64;
        A->symlist = xrealloc(A->symlist, sizeof(Sym *) * A->capsyms);
    }
    A->symlist[A->nsyms++] = s;
    return s;
}

static uint64_t cur_off(void) {
    return A->cur->type == SHT_NOBITS ? A->cur->size : A->cur->data.len;
}

static void out_bytes(const void *p, size_t n) {
    Section *s = A->cur;
    if (s->type == SHT_NOBITS) {
        const unsigned char *c = p;
        for (size_t i = 0; i < n; i++)
            if (c[i]) {
                as_error("non-zero data in section %s", s->name);
                break;
            }
        s->size += n;
        return;
    }
    sb_add(&s->data, p, n);
}
static void out8(int v) {
    unsigned char c = (unsigned char)v;
    out_bytes(&c, 1);
}
static void out_n(uint64_t v, int n) {
    unsigned char b[8];
    for (int i = 0; i < n; i++) b[i] = (unsigned char)(v >> (8 * i));
    out_bytes(b, n);
}

static void add_fixup(int size, int pcrel, Expr e, int extra, int is_call, int is_signed) {
    if (A->nfix == A->capfix) {
        A->capfix = A->capfix ? A->capfix * 2 : 256;
        A->fix = xrealloc(A->fix, sizeof(Fixup) * A->capfix);
    }
    Fixup *f = &A->fix[A->nfix++];
    f->sec = A->cur;
    f->off = cur_off();
    f->size = size;
    f->pcrel = pcrel;
    f->e = e;
    f->extra = extra;
    f->is_call = is_call;
    f->is_signed = is_signed;
    f->line = A->line;
    if (e.add) e.add->used = 1;
    out_n(0, size);
}

/* emit a value field: a constant, or a fixup when it involves symbols */
static void out_expr(Expr e, int size, int is_signed) {
    if (!e.add && !e.sub) {
        out_n((uint64_t)e.c, size);
        return;
    }
    add_fixup(size, 0, e, 0, 0, is_signed);
}

/* ---- lexical helpers ------------------------------------------------------------------- */
static const char *P;   /* current position in the line */

static void skip_ws(void) {
    while (*P == ' ' || *P == '\t') P++;
}

static int sym_start(int c) { return isalpha(c) || c == '_' || c == '.' || c == '$' || c >= 0x80; }
static int sym_char(int c) { return isalnum(c) || c == '_' || c == '.' || c == '$' || c == '@' || c >= 0x80; }

static char *read_name(void) {
    skip_ws();
    const char *s = P;
    if (*P == '"') {
        P++;
        s = P;
        while (*P && *P != '"') P++;
        char *n = astrndup(s, P - s);
        if (*P) P++;
        return n;
    }
    if (!sym_start((unsigned char)*P)) return NULL;
    while (sym_char((unsigned char)*P)) P++;
    return astrndup(s, P - s);
}

static int expect(char c) {
    skip_ws();
    if (*P != c) {
        as_error("expected '%c' near '%s'", c, P);
        return 0;
    }
    P++;
    return 1;
}

/* ---- expressions ---------------------------------------------------------------------- */
static Sym *here_sym(void) {
    char name[32];
    snprintf(name, sizeof name, ".L.here.%d", A->anon++);
    Sym *s = get_sym(name);
    s->sec = A->cur;
    s->value = cur_off();
    s->defined = 1;
    return s;
}

static int parse_number(int64_t *v) {
    skip_ws();
    const char *s = P;
    if (*P == '\'') {
        /* 'c character constant */
        P++;
        if (*P == '\\') {
            P++;
            switch (*P) {
            case 'n': *v = 10; break;
            case 't': *v = 9; break;
            case '0': *v = 0; break;
            default: *v = (unsigned char)*P;
            }
        } else {
            *v = (unsigned char)*P;
        }
        if (*P) P++;
        if (*P == '\'') P++;
        return 1;
    }
    if (!isdigit((unsigned char)*P)) return 0;
    uint64_t r = 0;
    if (P[0] == '0' && (P[1] == 'x' || P[1] == 'X')) {
        P += 2;
        while (isxdigit((unsigned char)*P)) {
            int c = (unsigned char)*P++;
            r = r * 16 + (isdigit(c) ? c - '0' : (tolower(c) - 'a' + 10));
        }
    } else if (P[0] == '0' && (P[1] == 'b' || P[1] == 'B') && (P[2] == '0' || P[2] == '1')) {
        P += 2;
        while (*P == '0' || *P == '1') r = r * 2 + (*P++ - '0');
    } else if (P[0] == '0' && isdigit((unsigned char)P[1])) {
        while (*P >= '0' && *P <= '7') r = r * 8 + (*P++ - '0');
    } else {
        while (isdigit((unsigned char)*P)) r = r * 10 + (*P++ - '0');
    }
    /* 1f / 1b refer to numeric local labels */
    if ((*P == 'f' || *P == 'b') && !sym_char((unsigned char)P[1])) {
        P = s;
        return 0;
    }
    *v = (int64_t)r;
    return 1;
}

static int parse_expr(Expr *e);

static int parse_term(Expr *e) {
    skip_ws();
    memset(e, 0, sizeof *e);
    if (*P == '-') {
        P++;
        if (!parse_term(e)) return 0;
        if (e->add || e->sub) {
            Sym *t = e->add;
            e->add = e->sub;
            e->sub = t;
        }
        e->c = (int64_t)(0 - (uint64_t)e->c);
        return 1;
    }
    if (*P == '+') {
        P++;
        return parse_term(e);
    }
    if (*P == '~') {
        P++;
        if (!parse_term(e)) return 0;
        if (e->add || e->sub) as_error("cannot complement a symbol");
        e->c = ~e->c;
        return 1;
    }
    if (*P == '(') {
        const char *save = P;
        P++;
        skip_ws();
        if (*P == '%' || *P == ',') {
            P = save;
            return 0;
        }
        if (!parse_expr(e)) return 0;
        skip_ws();
        if (*P != ')') {
            as_error("expected ')' in expression");
            return 0;
        }
        P++;
        return 1;
    }
    int64_t v;
    if (isdigit((unsigned char)P[0]) && !isdigit((unsigned char)P[1]) && (P[1] == 'f' || P[1] == 'b') &&
        !sym_char((unsigned char)P[2])) {
        /* numeric local label: 1b = the last "1:", 1f = the next one */
        int d = P[0] - '0';
        int inst = P[1] == 'b' ? A->numlabel[d] - 1 : A->numlabel[d];
        if (inst < 0) {
            as_error("backward reference to numeric label %d with no definition", d);
            inst = 0;
        }
        char name[32];
        snprintf(name, sizeof name, ".L.num.%d.%d", d, inst);
        P += 2;
        e->add = get_sym(name);
        return 1;
    }
    if (parse_number(&v)) {
        e->c = v;
        return 1;
    }
    if (*P == '.' && !sym_char((unsigned char)P[1])) {
        P++;
        e->add = here_sym();
        return 1;
    }
    char *name = read_name();
    if (!name) return 0;
    Sym *s = get_sym(name);
    if (s->is_set && s->defined) {
        /* a .set symbol with an absolute value */
        if (s->is_abs) {
            e->c = (int64_t)s->value;
            return 1;
        }
    }
    e->add = s;
    return 1;
}

static int parse_mul(Expr *e) {
    if (!parse_term(e)) return 0;
    for (;;) {
        skip_ws();
        char op = *P;
        if (op != '*' && op != '/' && op != '%' && !(op == '<' && P[1] == '<') && !(op == '>' && P[1] == '>')) return 1;
        P += (op == '<' || op == '>') ? 2 : 1;
        Expr r;
        if (!parse_term(&r)) {
            as_error("missing operand");
            return 0;
        }
        if (e->add || e->sub || r.add || r.sub) {
            as_error("invalid operation on a symbol");
            return 0;
        }
        if ((op == '/' || op == '%') && r.c == 0) {
            as_error("division by zero");
            return 0;
        }
        if (op == '*') e->c = (int64_t)((uint64_t)e->c * (uint64_t)r.c);
        else if (op == '/') e->c /= r.c;
        else if (op == '%') e->c %= r.c;
        else if (op == '<') e->c = (int64_t)((uint64_t)e->c << (r.c & 63));
        else e->c >>= (r.c & 63);
    }
}

static int parse_expr(Expr *e) {
    if (!parse_mul(e)) return 0;
    for (;;) {
        skip_ws();
        if (*P != '+' && *P != '-' && *P != '|' && *P != '&' && *P != '^') return 1;
        char op = *P++;
        Expr r;
        if (!parse_mul(&r)) {
            as_error("missing operand after '%c'", op);
            return 0;
        }
        if (op == '+') {
            e->c = (int64_t)((uint64_t)e->c + (uint64_t)r.c);
            if (r.add) {
                if (e->add) {
                    as_error("cannot add two symbols");
                    return 0;
                }
                e->add = r.add;
            }
            if (r.sub) {
                if (e->sub) {
                    as_error("expression too complex");
                    return 0;
                }
                e->sub = r.sub;
            }
        } else if (op == '-') {
            e->c = (int64_t)((uint64_t)e->c - (uint64_t)r.c);
            if (r.add) {
                if (e->sub) {
                    as_error("expression too complex");
                    return 0;
                }
                e->sub = r.add;
            }
            if (r.sub) {
                if (e->add) {
                    as_error("expression too complex");
                    return 0;
                }
                e->add = r.sub;
            }
        } else {
            if (e->add || e->sub || r.add || r.sub) {
                as_error("invalid operation on a symbol");
                return 0;
            }
            if (op == '|') e->c |= r.c;
            else if (op == '&') e->c &= r.c;
            else e->c ^= r.c;
        }
    }
}

/* Simplify a - b when both are defined in the same section. */
static void fold_expr(Expr *e) {
    if (e->add && e->sub && e->add->defined && e->sub->defined && e->add->sec == e->sub->sec) {
        e->c += (int64_t)e->add->value - (int64_t)e->sub->value;
        e->add = e->sub = NULL;
    }
    if (e->add && e->add->is_abs && e->add->defined && !e->add->sec) {
        e->c += (int64_t)e->add->value;
        e->add = NULL;
    }
}

static int parse_const(int64_t *v) {
    Expr e;
    if (!parse_expr(&e)) {
        as_error("expected a constant expression");
        return 0;
    }
    fold_expr(&e);
    if (e.add || e.sub) {
        as_error("expression must be a constant");
        return 0;
    }
    *v = e.c;
    return 1;
}

/* ---- operands -------------------------------------------------------------------------- */
enum { OP_REG = 1, OP_XMM, OP_MEM, OP_IMM };

typedef struct {
    int type;
    int reg, size;
    int needrex;        /* spl/bpl/sil/dil */
    int high8;          /* ah/ch/dh/bh */
    int base, index, scale, rip;
    Expr disp, imm;
    int star;
} Op;

static const char *regs64[] = {"rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"};
static const char *regs32[] = {"eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi", "r8d", "r9d", "r10d", "r11d", "r12d", "r13d", "r14d", "r15d"};
static const char *regs16[] = {"ax", "cx", "dx", "bx", "sp", "bp", "si", "di", "r8w", "r9w", "r10w", "r11w", "r12w", "r13w", "r14w", "r15w"};
static const char *regs8[] = {"al", "cl", "dl", "bl", "spl", "bpl", "sil", "dil", "r8b", "r9b", "r10b", "r11b", "r12b", "r13b", "r14b", "r15b"};

/* parse "%name": returns 1 and fills op */
static int parse_reg(Op *op) {
    if (*P != '%') return 0;
    P++;
    const char *s = P;
    while (isalnum((unsigned char)*P)) P++;
    int n = (int)(P - s);
    char name[16];
    if (n <= 0 || n >= (int)sizeof name) {
        as_error("bad register name");
        return 0;
    }
    memcpy(name, s, n);
    name[n] = 0;
    for (char *c = name; *c; c++) *c = (char)tolower((unsigned char)*c);
    memset(op, 0, sizeof *op);
    for (int i = 0; i < 16; i++) {
        if (!strcmp(name, regs64[i])) { op->type = OP_REG; op->reg = i; op->size = 8; return 1; }
        if (!strcmp(name, regs32[i])) { op->type = OP_REG; op->reg = i; op->size = 4; return 1; }
        if (!strcmp(name, regs16[i])) { op->type = OP_REG; op->reg = i; op->size = 2; return 1; }
        if (!strcmp(name, regs8[i])) {
            op->type = OP_REG; op->reg = i; op->size = 1;
            op->needrex = i >= 4 && i < 8;
            return 1;
        }
    }
    static const char *hi8[] = {"ah", "ch", "dh", "bh"};
    for (int i = 0; i < 4; i++)
        if (!strcmp(name, hi8[i])) { op->type = OP_REG; op->reg = 4 + i; op->size = 1; op->high8 = 1; return 1; }
    if (!strncmp(name, "xmm", 3) && isdigit((unsigned char)name[3])) {
        int r = atoi(name + 3);
        if (r < 16) { op->type = OP_XMM; op->reg = r; op->size = 16; return 1; }
    }
    if (!strcmp(name, "rip")) { op->type = OP_REG; op->reg = -2; op->size = 8; return 1; }
    as_error("unknown register %%%s", name);
    return 0;
}

static int parse_operand(Op *op) {
    skip_ws();
    memset(op, 0, sizeof *op);
    op->base = op->index = -1;
    if (*P == '*') {
        op->star = 1;
        P++;
        skip_ws();
    }
    if (*P == '$') {
        P++;
        op->type = OP_IMM;
        if (!parse_expr(&op->imm)) {
            as_error("bad immediate");
            return 0;
        }
        fold_expr(&op->imm);
        return 1;
    }
    if (*P == '%') {
        int star = op->star;
        if (!parse_reg(op)) return 0;
        op->star = star;
        op->base = op->index = -1;
        return 1;
    }
    /* memory: disp(base,index,scale) or a bare expression (label / absolute address) */
    op->type = OP_MEM;
    op->scale = 1;
    skip_ws();
    const char *q = P + 1;
    while (*q == ' ' || *q == '\t') q++;
    if (*P != '(' || (*q != '%' && *q != ',')) {   /* "(sym)(%rip)": a parenthesized displacement */
        if (!parse_expr(&op->disp)) {
            as_error("bad operand near '%s'", P);
            return 0;
        }
        fold_expr(&op->disp);
    }
    skip_ws();
    if (*P == '(') {
        P++;
        skip_ws();
        if (*P == '%') {
            Op r;
            if (!parse_reg(&r)) return 0;
            if (r.reg == -2) op->rip = 1;
            else {
                if (r.size != 8) as_error("base register must be 64-bit");
                op->base = r.reg;
            }
        }
        skip_ws();
        if (*P == ',') {
            P++;
            skip_ws();
            Op r;
            if (!parse_reg(&r)) return 0;
            if (r.size != 8 || r.reg == 4) as_error("bad index register");
            op->index = r.reg;
            skip_ws();
            if (*P == ',') {
                P++;
                int64_t sc;
                if (!parse_const(&sc)) return 0;
                if (sc != 1 && sc != 2 && sc != 4 && sc != 8) as_error("scale factor must be 1, 2, 4 or 8");
                op->scale = (int)sc;
            }
        }
        if (!expect(')')) return 0;
    }
    return 1;
}

/* ---- encoding ---------------------------------------------------------------------------- */
static int fits8(int64_t v) { return v >= -128 && v <= 127; }
static int fits32(int64_t v) { return v >= INT32_MIN && v <= INT32_MAX; }
static int is_const(Expr *e) { return !e->add && !e->sub; }

typedef struct {
    int prefix66;       /* operand size 16 */
    int sse_prefix;     /* 0x66/0xF2/0xF3 mandatory prefix, 0 none */
    int rex_w;
    int force_rex;
} Enc;

/* Emit prefixes, REX, opcode, ModRM (+SIB, displacement) for reg field `regf` and
 * register-or-memory operand `rm`. imm_after: size of an immediate that follows (for
 * RIP-relative addressing). */
static void encode_modrm(Enc *enc, const unsigned char *opc, int opclen, int regf, Op *rm, int imm_after,
                         int regf_is_byte_rex) {
    int rex = 0;
    if (enc->rex_w) rex |= 8;
    if (regf >= 8) rex |= 4;
    if (rm->type == OP_REG || rm->type == OP_XMM) {
        if (rm->reg >= 8) rex |= 1;
    } else {
        if (rm->index >= 8) rex |= 2;
        if (rm->base >= 8) rex |= 1;
    }
    int need_rex = rex || enc->force_rex || (rm->type == OP_REG && rm->needrex) || regf_is_byte_rex;
    if (need_rex && rm->type == OP_REG && rm->high8) as_error("cannot use %%ah-%%bh with a REX prefix");
    if (enc->prefix66) out8(0x66);
    if (enc->sse_prefix) out8(enc->sse_prefix);
    if (need_rex) out8(0x40 | rex);
    for (int i = 0; i < opclen; i++) out8(opc[i]);
    int r = regf & 7;
    if (rm->type == OP_REG || rm->type == OP_XMM) {
        out8(0xc0 | (r << 3) | (rm->reg & 7));
        return;
    }
    if (rm->rip) {
        out8((r << 3) | 5);
        Expr e = rm->disp;
        if (is_const(&e)) {
            out_n((uint64_t)e.c, 4);
            return;
        }
        add_fixup(4, 1, e, imm_after, 0, 1);
        return;
    }
    if (rm->base < 0) {
        /* absolute or index-only: SIB with no base, disp32 */
        out8((r << 3) | 4);
        int idx = rm->index < 0 ? 4 : (rm->index & 7);
        int sc = rm->scale == 8 ? 3 : rm->scale == 4 ? 2 : rm->scale == 2 ? 1 : 0;
        out8((sc << 6) | (idx << 3) | 5);
        out_expr(rm->disp, 4, 1);
        return;
    }
    int mod;
    Expr d = rm->disp;
    if (is_const(&d) && d.c == 0 && (rm->base & 7) != 5) mod = 0;
    else if (is_const(&d) && fits8(d.c)) mod = 1;
    else mod = 2;
    if (rm->index >= 0 || (rm->base & 7) == 4) {
        out8((mod << 6) | (r << 3) | 4);
        int idx = rm->index < 0 ? 4 : (rm->index & 7);
        int sc = rm->scale == 8 ? 3 : rm->scale == 4 ? 2 : rm->scale == 2 ? 1 : 0;
        out8((sc << 6) | (idx << 3) | (rm->base & 7));
    } else {
        out8((mod << 6) | (r << 3) | (rm->base & 7));
    }
    if (mod == 1) out8((int)d.c);
    else if (mod == 2) {
        if (is_const(&d) && !fits32(d.c)) as_error("displacement out of range");
        out_expr(d, 4, 1);
    }
}

static void out_imm(Expr e, int size) {
    if (is_const(&e)) {
        out_n((uint64_t)e.c, size);
        return;
    }
    add_fixup(size, 0, e, 0, 0, size == 4);
}

/* ---- instruction table helpers ------------------------------------------------------- */
static const char *ccnames[][3] = {
    {"o", 0, 0}, {"no", 0, 0}, {"b", "c", "nae"}, {"ae", "nb", "nc"}, {"e", "z", 0}, {"ne", "nz", 0},
    {"be", "na", 0}, {"a", "nbe", 0}, {"s", 0, 0}, {"ns", 0, 0}, {"p", "pe", 0}, {"np", "po", 0},
    {"l", "nge", 0}, {"ge", "nl", 0}, {"le", "ng", 0}, {"g", "nle", 0},
};

static int cond_code(const char *s) {
    for (int i = 0; i < 16; i++)
        for (int j = 0; j < 3; j++)
            if (ccnames[i][j] && !strcmp(s, ccnames[i][j])) return i;
    return -1;
}

static int suffix_size(char c) {
    switch (c) {
    case 'b': return 1;
    case 'w': return 2;
    case 'l': return 4;
    case 'q': return 8;
    }
    return 0;
}

/* operand size from registers, or the suffix */
static int op_size(int sfx, Op *ops, int nops) {
    int sz = 0;
    for (int i = 0; i < nops; i++)
        if (ops[i].type == OP_REG && ops[i].reg != -2) {
            if (sz && sz != ops[i].size && !sfx) {
                as_error("operand size mismatch");
                return sz;
            }
            if (!sz) sz = ops[i].size;
        }
    if (sfx) {
        if (sz && sz != sfx) as_error("operand size does not match the instruction suffix");
        return sfx;
    }
    if (!sz) as_error("ambiguous operand size (add a b/w/l/q suffix)");
    return sz ? sz : 4;
}

static void set_size(Enc *e, int size) {
    memset(e, 0, sizeof *e);
    if (size == 2) e->prefix66 = 1;
    if (size == 8) e->rex_w = 1;
}

static int is_rm(Op *o) { return o->type == OP_REG || o->type == OP_MEM; }

/* ALU ops: add or adc sbb and sub xor cmp */
static void enc_alu(int ext, int sfx, Op *ops, int n) {
    if (n != 2) {
        as_error("expected two operands");
        return;
    }
    Op *src = &ops[0], *dst = &ops[1];
    int sz = op_size(sfx, ops, 2);
    Enc e;
    set_size(&e, sz);
    if (src->type == OP_IMM && is_rm(dst)) {
        if (sz == 1) {
            unsigned char op = 0x80;
            encode_modrm(&e, &op, 1, ext, dst, 1, 0);
            out_imm(src->imm, 1);
        } else if (is_const(&src->imm) && fits8(src->imm.c)) {
            unsigned char op = 0x83;
            encode_modrm(&e, &op, 1, ext, dst, 1, 0);
            out8((int)src->imm.c);
        } else {
            unsigned char op = 0x81;
            int isz = sz == 2 ? 2 : 4;
            encode_modrm(&e, &op, 1, ext, dst, isz, 0);
            if (is_const(&src->imm) && sz == 8 && !fits32(src->imm.c)) as_error("immediate out of range");
            out_imm(src->imm, isz);
        }
        return;
    }
    if (src->type == OP_REG && is_rm(dst)) {
        unsigned char op = (unsigned char)(ext * 8 + (sz == 1 ? 0 : 1));
        encode_modrm(&e, &op, 1, src->reg, dst, 0, src->needrex);
        return;
    }
    if (src->type == OP_MEM && dst->type == OP_REG) {
        unsigned char op = (unsigned char)(ext * 8 + (sz == 1 ? 2 : 3));
        encode_modrm(&e, &op, 1, dst->reg, src, 0, dst->needrex);
        return;
    }
    as_error("invalid operands");
}

static void enc_mov(int sfx, Op *ops, int n) {
    if (n != 2) {
        as_error("expected two operands");
        return;
    }
    Op *src = &ops[0], *dst = &ops[1];
    int sz = op_size(sfx, ops, 2);
    Enc e;
    set_size(&e, sz);
    if (src->type == OP_IMM && dst->type == OP_REG) {
        if (sz == 8) {
            if (is_const(&src->imm) && !fits32(src->imm.c)) {
                /* movabs */
                int rex = 0x48 | (dst->reg >= 8 ? 1 : 0);
                out8(rex);
                out8(0xb8 + (dst->reg & 7));
                out_n((uint64_t)src->imm.c, 8);
                return;
            }
            unsigned char op = 0xc7;
            encode_modrm(&e, &op, 1, 0, dst, 4, 0);
            out_imm(src->imm, 4);
            return;
        }
        if (sz == 2) out8(0x66);
        if (dst->reg >= 8 || dst->needrex) out8(0x40 | (dst->reg >= 8 ? 1 : 0));
        if (sz == 1) {
            out8(0xb0 + (dst->reg & 7));
            out_imm(src->imm, 1);
        } else {
            out8(0xb8 + (dst->reg & 7));
            out_imm(src->imm, sz);
        }
        return;
    }
    if (src->type == OP_IMM && dst->type == OP_MEM) {
        unsigned char op = sz == 1 ? 0xc6 : 0xc7;
        int isz = sz == 1 ? 1 : sz == 2 ? 2 : 4;
        encode_modrm(&e, &op, 1, 0, dst, isz, 0);
        out_imm(src->imm, isz);
        return;
    }
    if (src->type == OP_REG && is_rm(dst)) {
        unsigned char op = sz == 1 ? 0x88 : 0x89;
        encode_modrm(&e, &op, 1, src->reg, dst, 0, src->needrex);
        return;
    }
    if (src->type == OP_MEM && dst->type == OP_REG) {
        unsigned char op = sz == 1 ? 0x8a : 0x8b;
        encode_modrm(&e, &op, 1, dst->reg, src, 0, dst->needrex);
        return;
    }
    as_error("invalid operands for mov");
}

/* movzx/movsx: from size fs to size ts */
static void enc_movx(int sign, int fs, int ts, Op *ops, int n) {
    if (n != 2 || ops[1].type != OP_REG || !is_rm(&ops[0])) {
        as_error("invalid operands for movs/movz");
        return;
    }
    if (ops[0].type == OP_REG && ops[0].size != fs) as_error("operand size mismatch");
    if (ops[1].size != ts) as_error("operand size mismatch");
    Enc e;
    set_size(&e, ts);
    if (fs == 4) {
        if (!sign || ts != 8) {
            as_error("invalid movslq form");
            return;
        }
        unsigned char op = 0x63;
        encode_modrm(&e, &op, 1, ops[1].reg, &ops[0], 0, 0);
        return;
    }
    unsigned char op[2] = {0x0f, (unsigned char)((sign ? 0xbe : 0xb6) + (fs == 2 ? 1 : 0))};
    encode_modrm(&e, op, 2, ops[1].reg, &ops[0], 0, ops[0].type == OP_REG && ops[0].needrex);
}

static void enc_unary_f7(int ext, int sfx, Op *ops, int n) {
    if (n != 1 || !is_rm(&ops[0])) {
        as_error("expected one register or memory operand");
        return;
    }
    int sz = op_size(sfx, ops, 1);
    Enc e;
    set_size(&e, sz);
    unsigned char op = sz == 1 ? 0xf6 : 0xf7;
    encode_modrm(&e, &op, 1, ext, &ops[0], 0, 0);
}

static void enc_incdec(int ext, int sfx, Op *ops, int n) {
    if (n != 1 || !is_rm(&ops[0])) {
        as_error("expected one register or memory operand");
        return;
    }
    int sz = op_size(sfx, ops, 1);
    Enc e;
    set_size(&e, sz);
    unsigned char op = sz == 1 ? 0xfe : 0xff;
    encode_modrm(&e, &op, 1, ext, &ops[0], 0, 0);
}

static void enc_shift(int ext, int sfx, Op *ops, int n) {
    Op *cnt = NULL, *dst;
    if (n == 1) dst = &ops[0];
    else if (n == 2) {
        cnt = &ops[0];
        dst = &ops[1];
    } else {
        as_error("bad shift operands");
        return;
    }
    if (!is_rm(dst)) {
        as_error("bad shift destination");
        return;
    }
    int sz = op_size(sfx, dst, 1);
    Enc e;
    set_size(&e, sz);
    if (!cnt || (cnt->type == OP_IMM && is_const(&cnt->imm) && cnt->imm.c == 1)) {
        unsigned char op = sz == 1 ? 0xd0 : 0xd1;
        encode_modrm(&e, &op, 1, ext, dst, 0, 0);
    } else if (cnt->type == OP_IMM) {
        unsigned char op = sz == 1 ? 0xc0 : 0xc1;
        encode_modrm(&e, &op, 1, ext, dst, 1, 0);
        out_imm(cnt->imm, 1);
    } else if (cnt->type == OP_REG && cnt->reg == 1 && cnt->size == 1) {
        unsigned char op = sz == 1 ? 0xd2 : 0xd3;
        encode_modrm(&e, &op, 1, ext, dst, 0, 0);
    } else {
        as_error("shift count must be an immediate or %%cl");
    }
}

static void enc_test(int sfx, Op *ops, int n) {
    if (n != 2) {
        as_error("expected two operands");
        return;
    }
    int sz = op_size(sfx, ops, 2);
    Enc e;
    set_size(&e, sz);
    if (ops[0].type == OP_IMM && is_rm(&ops[1])) {
        unsigned char op = sz == 1 ? 0xf6 : 0xf7;
        int isz = sz == 1 ? 1 : sz == 2 ? 2 : 4;
        encode_modrm(&e, &op, 1, 0, &ops[1], isz, 0);
        out_imm(ops[0].imm, isz);
        return;
    }
    Op *r = ops[0].type == OP_REG ? &ops[0] : &ops[1];
    Op *m = r == &ops[0] ? &ops[1] : &ops[0];
    if (r->type != OP_REG || !is_rm(m)) {
        as_error("invalid operands for test");
        return;
    }
    unsigned char op = sz == 1 ? 0x84 : 0x85;
    encode_modrm(&e, &op, 1, r->reg, m, 0, r->needrex);
}

static void enc_branch_target(Op *op, int is_call) {
    /* rel32 to a label */
    Expr e = op->type == OP_MEM ? op->disp : op->imm;
    if (op->type == OP_MEM && (op->base >= 0 || op->index >= 0 || op->rip)) {
        as_error("bad branch target");
        return;
    }
    add_fixup(4, 1, e, 0, is_call, 1);
}

static void enc_sse(int prefix, const unsigned char *opc, int opclen, int w, Op *reg, Op *rm, int imm_after) {
    Enc e;
    memset(&e, 0, sizeof e);
    e.sse_prefix = prefix;
    e.rex_w = w;
    encode_modrm(&e, opc, opclen, reg->reg, rm, imm_after, 0);
}

/* ---- the instruction dispatcher ------------------------------------------------------------- */
typedef struct {
    const char *name;
    int prefix;             /* mandatory prefix */
    unsigned char op;       /* second opcode byte after 0x0f */
} SseOp;

static const SseOp sse_arith[] = {
    {"addss", 0xf3, 0x58}, {"addsd", 0xf2, 0x58}, {"subss", 0xf3, 0x5c}, {"subsd", 0xf2, 0x5c},
    {"mulss", 0xf3, 0x59}, {"mulsd", 0xf2, 0x59}, {"divss", 0xf3, 0x5e}, {"divsd", 0xf2, 0x5e},
    {"sqrtss", 0xf3, 0x51}, {"sqrtsd", 0xf2, 0x51}, {"minss", 0xf3, 0x5d}, {"minsd", 0xf2, 0x5d},
    {"maxss", 0xf3, 0x5f}, {"maxsd", 0xf2, 0x5f}, {"ucomiss", 0, 0x2e}, {"ucomisd", 0x66, 0x2e},
    {"comiss", 0, 0x2f}, {"comisd", 0x66, 0x2f}, {"xorps", 0, 0x57}, {"xorpd", 0x66, 0x57},
    {"andps", 0, 0x54}, {"andpd", 0x66, 0x54}, {"andnps", 0, 0x55}, {"andnpd", 0x66, 0x55},
    {"orps", 0, 0x56}, {"orpd", 0x66, 0x56}, {"pxor", 0x66, 0xef}, {"cvtss2sd", 0xf3, 0x5a},
    {"cvtsd2ss", 0xf2, 0x5a}, {"addps", 0, 0x58}, {"addpd", 0x66, 0x58}, {"mulps", 0, 0x59},
    {"mulpd", 0x66, 0x59}, {"subps", 0, 0x5c}, {"subpd", 0x66, 0x5c}, {"unpcklps", 0, 0x14},
    {"unpcklpd", 0x66, 0x14}, {"cvtps2pd", 0, 0x5a}, {"cvtpd2ps", 0x66, 0x5a}, {"pand", 0x66, 0xdb},
    {"por", 0x66, 0xeb}, {"paddq", 0x66, 0xd4}, {"psubq", 0x66, 0xfb}, {"pcmpeqb", 0x66, 0x74},
    {"punpcklqdq", 0x66, 0x6c},
};

static int do_sse(const char *mn, Op *ops, int n) {
    for (size_t i = 0; i < sizeof sse_arith / sizeof *sse_arith; i++) {
        if (strcmp(mn, sse_arith[i].name)) continue;
        if (n != 2 || ops[1].type != OP_XMM || (ops[0].type != OP_XMM && ops[0].type != OP_MEM)) {
            as_error("invalid operands for %s", mn);
            return 1;
        }
        unsigned char opc[2] = {0x0f, sse_arith[i].op};
        enc_sse(sse_arith[i].prefix, opc, 2, 0, &ops[1], &ops[0], 0);
        return 1;
    }
    /* movss/movsd/movaps/movups/movapd/movupd/movdqa/movdqu */
    static const struct { const char *n; int pre; unsigned char ld, st; } movs[] = {
        {"movss", 0xf3, 0x10, 0x11}, {"movsd", 0xf2, 0x10, 0x11}, {"movaps", 0, 0x28, 0x29},
        {"movups", 0, 0x10, 0x11}, {"movapd", 0x66, 0x28, 0x29}, {"movupd", 0x66, 0x10, 0x11},
        {"movdqa", 0x66, 0x6f, 0x7f}, {"movdqu", 0xf3, 0x6f, 0x7f},
    };
    for (size_t i = 0; i < sizeof movs / sizeof *movs; i++) {
        if (strcmp(mn, movs[i].n)) continue;
        if (n != 2) {
            as_error("expected two operands");
            return 1;
        }
        if (ops[1].type == OP_XMM && (ops[0].type == OP_XMM || ops[0].type == OP_MEM)) {
            unsigned char opc[2] = {0x0f, movs[i].ld};
            enc_sse(movs[i].pre, opc, 2, 0, &ops[1], &ops[0], 0);
        } else if (ops[0].type == OP_XMM && ops[1].type == OP_MEM) {
            unsigned char opc[2] = {0x0f, movs[i].st};
            enc_sse(movs[i].pre, opc, 2, 0, &ops[0], &ops[1], 0);
        } else {
            as_error("invalid operands for %s", mn);
        }
        return 1;
    }
    if (!strcmp(mn, "movd") || !strcmp(mn, "movq")) {
        if (n != 2) {
            as_error("expected two operands");
            return 1;
        }
        int w = mn[3] == 'q';
        if (ops[1].type == OP_XMM && (ops[0].type == OP_REG || (ops[0].type == OP_MEM && !w))) {
            unsigned char opc[2] = {0x0f, 0x6e};
            enc_sse(0x66, opc, 2, w, &ops[1], &ops[0], 0);
        } else if (ops[0].type == OP_XMM && (ops[1].type == OP_REG || (ops[1].type == OP_MEM && !w))) {
            unsigned char opc[2] = {0x0f, 0x7e};
            enc_sse(0x66, opc, 2, w, &ops[0], &ops[1], 0);
        } else if (w && ops[1].type == OP_XMM && (ops[0].type == OP_XMM || ops[0].type == OP_MEM)) {
            unsigned char opc[2] = {0x0f, 0x7e};
            enc_sse(0xf3, opc, 2, 0, &ops[1], &ops[0], 0);
        } else if (w && ops[0].type == OP_XMM && ops[1].type == OP_MEM) {
            unsigned char opc[2] = {0x0f, 0xd6};
            enc_sse(0x66, opc, 2, 0, &ops[0], &ops[1], 0);
        } else {
            return 0;   /* an integer movq */
        }
        return 1;
    }
    /* conversions with a general register: cvtsi2sd[lq], cvttsd2si[lq], ... */
    static const struct { const char *n; int pre; unsigned char op; int to_xmm; } cvts[] = {
        {"cvtsi2ss", 0xf3, 0x2a, 1}, {"cvtsi2sd", 0xf2, 0x2a, 1}, {"cvttss2si", 0xf3, 0x2c, 0},
        {"cvttsd2si", 0xf2, 0x2c, 0}, {"cvtss2si", 0xf3, 0x2d, 0}, {"cvtsd2si", 0xf2, 0x2d, 0},
    };
    for (size_t i = 0; i < sizeof cvts / sizeof *cvts; i++) {
        size_t l = strlen(cvts[i].n);
        if (strncmp(mn, cvts[i].n, l)) continue;
        int w;
        if (mn[l] == 0) w = -1;
        else if ((mn[l] == 'q' || mn[l] == 'l') && mn[l + 1] == 0) w = mn[l] == 'q';
        else continue;
        if (n != 2) {
            as_error("expected two operands");
            return 1;
        }
        unsigned char opc[2] = {0x0f, cvts[i].op};
        if (cvts[i].to_xmm) {
            if (ops[1].type != OP_XMM || !is_rm(&ops[0])) {
                as_error("invalid operands for %s", mn);
                return 1;
            }
            if (w < 0) {
                if (ops[0].type == OP_REG) w = ops[0].size == 8;
                else {
                    as_error("ambiguous operand size for %s", mn);
                    w = 0;
                }
            }
            enc_sse(cvts[i].pre, opc, 2, w, &ops[1], &ops[0], 0);
        } else {
            if (ops[1].type != OP_REG || (ops[0].type != OP_XMM && ops[0].type != OP_MEM)) {
                as_error("invalid operands for %s", mn);
                return 1;
            }
            if (w < 0) w = ops[1].size == 8;
            enc_sse(cvts[i].pre, opc, 2, w, &ops[1], &ops[0], 0);
        }
        return 1;
    }
    return 0;
}

static int64_t imm_const(Op *o) {
    if (o->type != OP_IMM || !is_const(&o->imm)) {
        as_error("expected a constant immediate");
        return 0;
    }
    return o->imm.c;
}

static void instruction(char *mn, Op *ops, int n, int rep) {
    int len = (int)strlen(mn);
    for (int i = 0; i < len; i++) mn[i] = (char)tolower((unsigned char)mn[i]);
    if (rep) out8(rep);

    /* no-operand instructions */
    static const struct { const char *n; const char *bytes; int len; } simple[] = {
        {"ret", "\xc3", 1}, {"retq", "\xc3", 1}, {"leave", "\xc9", 1}, {"leaveq", "\xc9", 1},
        {"nop", "\x90", 1}, {"hlt", "\xf4", 1}, {"int3", "\xcc", 1}, {"ud2", "\x0f\x0b", 2},
        {"syscall", "\x0f\x05", 2}, {"cltq", "\x48\x98", 2}, {"cdqe", "\x48\x98", 2},
        {"cqto", "\x48\x99", 2}, {"cqo", "\x48\x99", 2}, {"cltd", "\x99", 1}, {"cdq", "\x99", 1},
        {"cwtl", "\x98", 1}, {"cwde", "\x98", 1}, {"cbtw", "\x66\x98", 2}, {"cwtd", "\x66\x99", 2},
        {"movsb", "\xa4", 1}, {"movsq", "\x48\xa5", 2}, {"stosb", "\xaa", 1}, {"stosq", "\x48\xab", 2},
        {"stosl", "\xab", 1}, {"movsl", "\xa5", 1}, {"cmpsb", "\xa6", 1}, {"scasb", "\xae", 1},
        {"lodsb", "\xac", 1}, {"cld", "\xfc", 1}, {"std", "\xfd", 1}, {"pause", "\xf3\x90", 2},
        {"mfence", "\x0f\xae\xf0", 3}, {"rdtsc", "\x0f\x31", 2}, {"cpuid", "\x0f\xa2", 2},
        {"endbr64", "\xf3\x0f\x1e\xfa", 4},
    };
    if (n == 0) {
        for (size_t i = 0; i < sizeof simple / sizeof *simple; i++)
            if (!strcmp(mn, simple[i].n)) {
                out_bytes(simple[i].bytes, simple[i].len);
                return;
            }
    }
    if (do_sse(mn, ops, n)) return;

    /* jumps and calls */
    if (!strcmp(mn, "jmp") || !strcmp(mn, "jmpq") || !strcmp(mn, "call") || !strcmp(mn, "callq")) {
        int is_call = mn[0] == 'c';
        if (n != 1) {
            as_error("expected one operand");
            return;
        }
        if (ops[0].star) {
            Enc e;
            memset(&e, 0, sizeof e);
            unsigned char op = 0xff;
            encode_modrm(&e, &op, 1, is_call ? 2 : 4, &ops[0], 0, 0);
            return;
        }
        out8(is_call ? 0xe8 : 0xe9);
        enc_branch_target(&ops[0], is_call);
        return;
    }
    if (mn[0] == 'j' && cond_code(mn + 1) >= 0) {
        if (n != 1) {
            as_error("expected one operand");
            return;
        }
        out8(0x0f);
        out8(0x80 + cond_code(mn + 1));
        enc_branch_target(&ops[0], 0);
        return;
    }
    if (!strncmp(mn, "set", 3) && cond_code(mn + 3) >= 0) {
        if (n != 1 || !is_rm(&ops[0]) || (ops[0].type == OP_REG && ops[0].size != 1)) {
            as_error("set%s needs an 8-bit register or memory operand", mn + 3);
            return;
        }
        Enc e;
        memset(&e, 0, sizeof e);
        unsigned char opc[2] = {0x0f, (unsigned char)(0x90 + cond_code(mn + 3))};
        encode_modrm(&e, opc, 2, 0, &ops[0], 0, 0);
        return;
    }
    if (!strncmp(mn, "cmov", 4)) {
        char cc[8];
        snprintf(cc, sizeof cc, "%s", mn + 4);
        int sfx = 0, c = cond_code(cc);
        if (c < 0 && strlen(cc) > 1 && suffix_size(cc[strlen(cc) - 1])) {
            sfx = suffix_size(cc[strlen(cc) - 1]);
            cc[strlen(cc) - 1] = 0;
            c = cond_code(cc);
        }
        if (c >= 0) {
            if (n != 2 || ops[1].type != OP_REG || !is_rm(&ops[0])) {
                as_error("invalid operands for cmov");
                return;
            }
            int sz = op_size(sfx, ops, 2);
            Enc e;
            set_size(&e, sz);
            unsigned char opc[2] = {0x0f, (unsigned char)(0x40 + c)};
            encode_modrm(&e, opc, 2, ops[1].reg, &ops[0], 0, 0);
            return;
        }
    }
    /* movzx / movsx with explicit sizes */
    if (!strncmp(mn, "movz", 4) || !strncmp(mn, "movs", 4)) {
        int sign = mn[3] == 's';
        const char *s = mn + 4;
        if (strlen(s) == 2 && suffix_size(s[0]) && suffix_size(s[1])) {
            enc_movx(sign, suffix_size(s[0]), suffix_size(s[1]), ops, n);
            return;
        }
        if ((!strcmp(s, "x") || !strcmp(mn, "movsxd")) && n == 2 && ops[1].type == OP_REG) {
            int fs = ops[0].type == OP_REG ? ops[0].size : 0;
            if (!strcmp(mn, "movsxd")) fs = 4;
            if (!fs) as_error("ambiguous source size");
            else enc_movx(sign, fs, ops[1].size, ops, n);
            return;
        }
    }
    if (!strcmp(mn, "movabsq") || !strcmp(mn, "movabs")) {
        if (n != 2 || ops[0].type != OP_IMM || ops[1].type != OP_REG || ops[1].size != 8) {
            as_error("invalid operands for movabs");
            return;
        }
        out8(0x48 | (ops[1].reg >= 8 ? 1 : 0));
        out8(0xb8 + (ops[1].reg & 7));
        out_expr(ops[0].imm, 8, 0);
        return;
    }
    /* families with an optional size suffix */
    static const char *fams[] = {
        "add", "or", "adc", "sbb", "and", "sub", "xor", "cmp", "mov", "lea", "push", "pop",
        "not", "neg", "mul", "imul", "div", "idiv", "inc", "dec", "rol", "ror", "shl", "sal",
        "shr", "sar", "test", "xchg", "bt", "bts", "btr", "btc", "bswap", "bsr", "bsf",
    };
    char base[16];
    int sfx = 0;
    int fam = -1;
    for (int pass = 0; pass < 2 && fam < 0; pass++) {
        snprintf(base, sizeof base, "%s", mn);
        if (pass == 1) {
            int l = (int)strlen(base);
            if (l < 2 || !suffix_size(base[l - 1])) break;
            sfx = suffix_size(base[l - 1]);
            base[l - 1] = 0;
        }
        for (size_t i = 0; i < sizeof fams / sizeof *fams; i++)
            if (!strcmp(base, fams[i])) {
                fam = (int)i;
                break;
            }
    }
    if (fam < 0) {
        as_error("unknown instruction '%s'", mn);
        return;
    }
    const char *f = fams[fam];
    if (fam <= 7) {
        enc_alu(fam, sfx, ops, n);
        return;
    }
    if (!strcmp(f, "mov")) {
        enc_mov(sfx, ops, n);
        return;
    }
    if (!strcmp(f, "lea")) {
        if (n != 2 || ops[0].type != OP_MEM || ops[1].type != OP_REG) {
            as_error("invalid operands for lea");
            return;
        }
        int sz = op_size(sfx, &ops[1], 1);
        Enc e;
        set_size(&e, sz);
        unsigned char op = 0x8d;
        encode_modrm(&e, &op, 1, ops[1].reg, &ops[0], 0, 0);
        return;
    }
    if (!strcmp(f, "push") || !strcmp(f, "pop")) {
        int is_push = f[1] == 'u';
        if (n != 1) {
            as_error("expected one operand");
            return;
        }
        if (ops[0].type == OP_REG) {
            if (ops[0].size != 8) as_error("%s needs a 64-bit register", f);
            if (ops[0].reg >= 8) out8(0x41);
            out8((is_push ? 0x50 : 0x58) + (ops[0].reg & 7));
            return;
        }
        if (ops[0].type == OP_IMM && is_push) {
            if (is_const(&ops[0].imm) && fits8(ops[0].imm.c)) {
                out8(0x6a);
                out8((int)ops[0].imm.c);
            } else {
                out8(0x68);
                out_imm(ops[0].imm, 4);
            }
            return;
        }
        if (ops[0].type == OP_MEM) {
            Enc e;
            memset(&e, 0, sizeof e);
            unsigned char op = is_push ? 0xff : 0x8f;
            encode_modrm(&e, &op, 1, is_push ? 6 : 0, &ops[0], 0, 0);
            return;
        }
        as_error("invalid operand for %s", f);
        return;
    }
    if (!strcmp(f, "not")) { enc_unary_f7(2, sfx, ops, n); return; }
    if (!strcmp(f, "neg")) { enc_unary_f7(3, sfx, ops, n); return; }
    if (!strcmp(f, "mul")) { enc_unary_f7(4, sfx, ops, n); return; }
    if (!strcmp(f, "div")) { enc_unary_f7(6, sfx, ops, n); return; }
    if (!strcmp(f, "idiv")) { enc_unary_f7(7, sfx, ops, n); return; }
    if (!strcmp(f, "imul")) {
        if (n == 1) {
            enc_unary_f7(5, sfx, ops, n);
            return;
        }
        if (n == 2 && ops[1].type == OP_REG && is_rm(&ops[0])) {
            int sz = op_size(sfx, ops, 2);
            Enc e;
            set_size(&e, sz);
            unsigned char opc[2] = {0x0f, 0xaf};
            encode_modrm(&e, opc, 2, ops[1].reg, &ops[0], 0, 0);
            return;
        }
        if ((n == 3 || n == 2) && ops[0].type == OP_IMM) {
            Op *src = n == 3 ? &ops[1] : &ops[1];
            Op *dst = n == 3 ? &ops[2] : &ops[1];
            if (dst->type != OP_REG || !is_rm(src)) {
                as_error("invalid operands for imul");
                return;
            }
            int sz = op_size(sfx, dst, 1);
            Enc e;
            set_size(&e, sz);
            if (is_const(&ops[0].imm) && fits8(ops[0].imm.c)) {
                unsigned char op = 0x6b;
                encode_modrm(&e, &op, 1, dst->reg, src, 1, 0);
                out8((int)ops[0].imm.c);
            } else {
                unsigned char op = 0x69;
                encode_modrm(&e, &op, 1, dst->reg, src, sz == 2 ? 2 : 4, 0);
                out_imm(ops[0].imm, sz == 2 ? 2 : 4);
            }
            return;
        }
        as_error("invalid operands for imul");
        return;
    }
    if (!strcmp(f, "inc")) { enc_incdec(0, sfx, ops, n); return; }
    if (!strcmp(f, "dec")) { enc_incdec(1, sfx, ops, n); return; }
    if (!strcmp(f, "rol")) { enc_shift(0, sfx, ops, n); return; }
    if (!strcmp(f, "ror")) { enc_shift(1, sfx, ops, n); return; }
    if (!strcmp(f, "shl") || !strcmp(f, "sal")) { enc_shift(4, sfx, ops, n); return; }
    if (!strcmp(f, "shr")) { enc_shift(5, sfx, ops, n); return; }
    if (!strcmp(f, "sar")) { enc_shift(7, sfx, ops, n); return; }
    if (!strcmp(f, "test")) { enc_test(sfx, ops, n); return; }
    if (!strcmp(f, "xchg")) {
        if (n != 2) {
            as_error("expected two operands");
            return;
        }
        int sz = op_size(sfx, ops, 2);
        Enc e;
        set_size(&e, sz);
        Op *r = ops[0].type == OP_REG ? &ops[0] : &ops[1];
        Op *m = r == &ops[0] ? &ops[1] : &ops[0];
        unsigned char op = sz == 1 ? 0x86 : 0x87;
        encode_modrm(&e, &op, 1, r->reg, m, 0, r->needrex);
        return;
    }
    if (!strcmp(f, "bswap")) {
        if (n != 1 || ops[0].type != OP_REG || ops[0].size < 4) {
            as_error("bswap needs a 32- or 64-bit register");
            return;
        }
        int sz = op_size(sfx, ops, 1);
        if (sz == 8 || ops[0].reg >= 8) out8(0x40 | (sz == 8 ? 8 : 0) | (ops[0].reg >= 8 ? 1 : 0));
        out8(0x0f);
        out8(0xc8 + (ops[0].reg & 7));
        return;
    }
    if (!strcmp(f, "bsr") || !strcmp(f, "bsf")) {
        if (n != 2 || ops[1].type != OP_REG || !is_rm(&ops[0])) {
            as_error("invalid operands for %s", f);
            return;
        }
        int sz = op_size(sfx, ops, 2);
        Enc e;
        set_size(&e, sz);
        unsigned char opc[2] = {0x0f, (unsigned char)(f[2] == 'r' ? 0xbd : 0xbc)};
        encode_modrm(&e, opc, 2, ops[1].reg, &ops[0], 0, 0);
        return;
    }
    if (f[0] == 'b' && f[1] == 't') {
        int ext = !strcmp(f, "bt") ? 4 : !strcmp(f, "bts") ? 5 : !strcmp(f, "btr") ? 6 : 7;
        if (n != 2 || !is_rm(&ops[1])) {
            as_error("invalid operands for %s", f);
            return;
        }
        int sz = op_size(sfx, &ops[1], 1);
        Enc e;
        set_size(&e, sz);
        if (ops[0].type == OP_IMM) {
            unsigned char opc[2] = {0x0f, 0xba};
            encode_modrm(&e, opc, 2, ext, &ops[1], 1, 0);
            out8((int)imm_const(&ops[0]));
        } else if (ops[0].type == OP_REG) {
            static const unsigned char rr[] = {0, 0, 0, 0, 0xa3, 0xab, 0xb3, 0xbb};
            unsigned char opc[2] = {0x0f, rr[ext]};
            encode_modrm(&e, opc, 2, ops[0].reg, &ops[1], 0, 0);
        } else {
            as_error("invalid operands for %s", f);
        }
        return;
    }
    as_error("unsupported instruction '%s'", mn);
}

/* ---- directives -------------------------------------------------------------------------- */
static void switch_section(Section *s) {
    if (s != A->cur) A->prev = A->cur;
    A->cur = s;
}

static void do_align(int64_t a, int fill_set, int fill) {
    if (a <= 0) return;
    if (a & (a - 1)) {
        as_error("alignment must be a power of 2");
        return;
    }
    if ((uint64_t)a > A->cur->align) A->cur->align = (uint64_t)a;
    uint64_t off = cur_off();
    uint64_t pad = (uint64_t)((a - (int64_t)(off % (uint64_t)a)) % a);
    int f = fill_set ? fill : ((A->cur->flags & SHF_EXECINSTR) ? 0x90 : 0);
    for (uint64_t i = 0; i < pad; i++) out8(f);
}

static char *parse_string(int *len) {
    skip_ws();
    if (*P != '"') {
        as_error("expected a string");
        return NULL;
    }
    P++;
    StrBuf b = {0};
    while (*P && *P != '"') {
        int c = (unsigned char)*P++;
        if (c == '\\') {
            c = (unsigned char)*P++;
            switch (c) {
            case 'n': c = 10; break;
            case 't': c = 9; break;
            case 'r': c = 13; break;
            case 'b': c = 8; break;
            case 'f': c = 12; break;
            case 'v': c = 11; break;
            case 'a': c = 7; break;
            case 'e': c = 27; break;
            case 'x': {
                int v = 0;
                while (isxdigit((unsigned char)*P)) {
                    int d = (unsigned char)*P++;
                    v = v * 16 + (isdigit(d) ? d - '0' : tolower(d) - 'a' + 10);
                }
                c = v & 0xff;
                break;
            }
            default:
                if (c >= '0' && c <= '7') {
                    int v = c - '0';
                    for (int i = 0; i < 2 && *P >= '0' && *P <= '7'; i++) v = v * 8 + (*P++ - '0');
                    c = v & 0xff;
                }
            }
        }
        sb_putc(&b, c);
    }
    if (*P != '"') as_error("unterminated string");
    else P++;
    *len = (int)b.len;
    char *s = astrndup(b.p ? b.p : "", b.len);
    sb_free(&b);
    return s;
}

static void data_list(int size) {
    for (;;) {
        Expr e;
        skip_ws();
        if (!*P) break;
        if (!parse_expr(&e)) {
            as_error("expected an expression");
            return;
        }
        fold_expr(&e);
        if (e.add || e.sub) {
            if (size == 8 || size == 4) add_fixup(size, 0, e, 0, 0, 0);
            else if (size == 2 || size == 1) add_fixup(size, 0, e, 0, 0, 0);
        } else {
            out_n((uint64_t)e.c, size);
        }
        skip_ws();
        if (*P != ',') break;
        P++;
    }
}

static void float_list(int size) {
    for (;;) {
        skip_ws();
        if (!*P) break;
        char *end;
        double d = strtod(P, &end);
        if (end == P) {
            as_error("expected a floating-point number");
            return;
        }
        P = end;
        if (size == 4) {
            float f = (float)d;
            out_bytes(&f, 4);
        } else {
            out_bytes(&d, 8);
        }
        skip_ws();
        if (*P != ',') break;
        P++;
    }
}

static void directive(const char *d) {
    if (!strcmp(d, ".text") || !strcmp(d, ".data") || !strcmp(d, ".bss")) {
        uint32_t t;
        uint64_t fl;
        default_section_kind(d, &t, &fl);
        switch_section(get_section(d, t, fl));
        return;
    }
    if (!strcmp(d, ".section") || !strcmp(d, ".pushsection")) {
        char *name;
        skip_ws();
        if (*P == '"') name = read_name();
        else {
            const char *s0 = P;
            while (*P && *P != ',' && *P != ' ' && *P != '\t') P++;
            name = P > s0 ? astrndup(s0, P - s0) : NULL;
        }
        if (!name) {
            as_error("expected a section name");
            return;
        }
        uint32_t type;
        uint64_t flags;
        default_section_kind(name, &type, &flags);
        int entsize = 0;
        skip_ws();
        if (*P == ',') {
            P++;
            int len;
            char *fl = parse_string(&len);
            if (fl) {
                flags = 0;
                for (char *c = fl; *c; c++) {
                    if (*c == 'a') flags |= SHF_ALLOC;
                    else if (*c == 'w') flags |= SHF_WRITE;
                    else if (*c == 'x') flags |= SHF_EXECINSTR;
                    else if (*c == 'M') flags |= SHF_MERGE;
                    else if (*c == 'S') flags |= SHF_STRINGS;
                    else if (*c == 'T') flags |= SHF_TLS;
                    else if (*c == 'G') flags |= SHF_GROUP;
                }
            }
            skip_ws();
            if (*P == ',') {
                P++;
                skip_ws();
                if (*P == '@' || *P == '%') P++;
                char *t = read_name();
                if (t) {
                    if (!strcmp(t, "progbits")) type = SHT_PROGBITS;
                    else if (!strcmp(t, "nobits")) type = SHT_NOBITS;
                    else if (!strcmp(t, "note")) type = SHT_NOTE;
                    else if (!strcmp(t, "init_array")) type = SHT_INIT_ARRAY;
                    else if (!strcmp(t, "fini_array")) type = SHT_FINI_ARRAY;
                    else if (!strcmp(t, "preinit_array")) type = SHT_PREINIT_ARRAY;
                }
                skip_ws();
                if (*P == ',') {
                    P++;
                    int64_t es;
                    if (parse_const(&es)) entsize = (int)es;
                }
            }
            flags &= ~(uint64_t)SHF_GROUP;
        }
        Section *s = get_section(name, type, flags);
        if (entsize) s->entsize = entsize;
        switch_section(s);
        return;
    }
    if (!strcmp(d, ".previous") || !strcmp(d, ".popsection")) {
        if (A->prev) {
            Section *t = A->cur;
            A->cur = A->prev;
            A->prev = t;
        }
        return;
    }
    if (!strcmp(d, ".globl") || !strcmp(d, ".global") || !strcmp(d, ".weak") || !strcmp(d, ".local") ||
        !strcmp(d, ".hidden") || !strcmp(d, ".protected") || !strcmp(d, ".internal") || !strcmp(d, ".extern")) {
        for (;;) {
            char *name = read_name();
            if (!name) {
                as_error("expected a symbol name");
                return;
            }
            Sym *s = get_sym(name);
            if (!strcmp(d, ".globl") || !strcmp(d, ".global")) s->global_decl = 1;
            else if (!strcmp(d, ".weak")) s->weak_decl = 1;
            else if (!strcmp(d, ".local")) s->local_decl = 1;
            skip_ws();
            if (*P != ',') break;
            P++;
        }
        return;
    }
    if (!strcmp(d, ".type")) {
        char *name = read_name();
        if (!name) return;
        Sym *s = get_sym(name);
        skip_ws();
        if (*P == ',') P++;
        skip_ws();
        if (*P == '@' || *P == '%' || *P == '"') P++;
        char *t = read_name();
        if (t && (!strcmp(t, "function") || !strcmp(t, "gnu_indirect_function"))) s->type = STT_FUNC;
        else if (t && !strcmp(t, "object")) s->type = STT_OBJECT;
        else if (t && !strcmp(t, "tls_object")) s->type = STT_TLS;
        return;
    }
    if (!strcmp(d, ".size")) {
        char *name = read_name();
        if (!name) return;
        Sym *s = get_sym(name);
        skip_ws();
        if (*P == ',') P++;
        Expr e;
        if (!parse_expr(&e)) return;
        fold_expr(&e);
        if (!e.add && !e.sub) s->size = (uint64_t)e.c;
        else if (e.add && e.add->sec == A->cur && !e.sub) s->size = 0;
        return;
    }
    if (!strcmp(d, ".align") || !strcmp(d, ".balign") || !strcmp(d, ".p2align")) {
        int64_t a, fill = 0;
        if (!parse_const(&a)) return;
        int fill_set = 0;
        skip_ws();
        if (*P == ',') {
            P++;
            skip_ws();
            if (*P != ',') {
                if (!parse_const(&fill)) return;
                fill_set = 1;
            }
        }
        if (!strcmp(d, ".p2align")) a = (int64_t)1 << a;
        do_align(a, fill_set, (int)fill);
        return;
    }
    if (!strcmp(d, ".byte")) { data_list(1); return; }
    if (!strcmp(d, ".short") || !strcmp(d, ".word") || !strcmp(d, ".value") || !strcmp(d, ".2byte") ||
        !strcmp(d, ".hword")) { data_list(2); return; }
    if (!strcmp(d, ".long") || !strcmp(d, ".int") || !strcmp(d, ".4byte")) { data_list(4); return; }
    if (!strcmp(d, ".quad") || !strcmp(d, ".8byte")) { data_list(8); return; }
    if (!strcmp(d, ".float") || !strcmp(d, ".single")) { float_list(4); return; }
    if (!strcmp(d, ".double")) { float_list(8); return; }
    if (!strcmp(d, ".ascii") || !strcmp(d, ".asciz") || !strcmp(d, ".string")) {
        for (;;) {
            int len;
            char *s = parse_string(&len);
            if (!s) return;
            out_bytes(s, len);
            if (strcmp(d, ".ascii")) out8(0);
            skip_ws();
            if (*P != ',') break;
            P++;
        }
        return;
    }
    if (!strcmp(d, ".zero") || !strcmp(d, ".skip") || !strcmp(d, ".space")) {
        int64_t n, fill = 0;
        if (!parse_const(&n)) return;
        skip_ws();
        if (*P == ',') {
            P++;
            if (!parse_const(&fill)) return;
        }
        if (n < 0 || n > (1 << 30)) {
            as_error("bad size for %s", d);
            return;
        }
        if (A->cur->type == SHT_NOBITS) {
            if (fill) as_error("non-zero fill in a NOBITS section");
            A->cur->size += n;
            return;
        }
        for (int64_t i = 0; i < n; i++) out8((int)fill);
        return;
    }
    if (!strcmp(d, ".fill")) {
        int64_t rep, size = 1, val = 0;
        if (!parse_const(&rep)) return;
        skip_ws();
        if (*P == ',') {
            P++;
            if (!parse_const(&size)) return;
            skip_ws();
            if (*P == ',') {
                P++;
                if (!parse_const(&val)) return;
            }
        }
        if (size > 8) size = 8;
        for (int64_t i = 0; i < rep; i++) out_n((uint64_t)val, (int)size);
        return;
    }
    if (!strcmp(d, ".comm") || !strcmp(d, ".lcomm")) {
        char *name = read_name();
        if (!name) {
            as_error("expected a symbol name");
            return;
        }
        int64_t size, align = 1;
        if (!expect(',') || !parse_const(&size)) return;
        skip_ws();
        if (*P == ',') {
            P++;
            if (!parse_const(&align)) return;
        }
        Sym *s = get_sym(name);
        if (!strcmp(d, ".lcomm")) {
            Section *save = A->cur;
            uint32_t t;
            uint64_t fl;
            default_section_kind(".bss", &t, &fl);
            A->cur = get_section(".bss", t, fl);
            do_align(align, 0, 0);
            s->sec = A->cur;
            s->value = cur_off();
            s->defined = 1;
            s->size = (uint64_t)size;
            A->cur->size += size;
            A->cur = save;
            return;
        }
        if (s->defined && !s->is_common) {
            return;     /* a real definition wins */
        }
        s->is_common = 1;
        s->defined = 1;
        s->global_decl = 1;
        s->size = (uint64_t)size > s->size ? (uint64_t)size : s->size;
        s->value = (uint64_t)align > s->value ? (uint64_t)align : s->value;
        s->type = STT_OBJECT;
        return;
    }
    if (!strcmp(d, ".set") || !strcmp(d, ".equ")) {
        char *name = read_name();
        if (!name || !expect(',')) return;
        Expr e;
        if (!parse_expr(&e)) return;
        fold_expr(&e);
        Sym *s = get_sym(name);
        s->is_set = 1;
        if (!e.add && !e.sub) {
            s->is_abs = 1;
            s->value = (uint64_t)e.c;
            s->defined = 1;
            s->sec = NULL;
        } else if (e.add && !e.sub && e.add->defined) {
            s->sec = e.add->sec;
            s->value = e.add->value + (uint64_t)e.c;
            s->defined = 1;
        } else {
            as_error(".set with an unsupported expression");
        }
        return;
    }
    if (!strcmp(d, ".file") || !strcmp(d, ".ident") || !strcmp(d, ".loc") || !strncmp(d, ".cfi_", 5) ||
        !strcmp(d, ".code64") || !strcmp(d, ".att_syntax") || !strcmp(d, ".sleb128") || !strcmp(d, ".uleb128") ||
        !strcmp(d, ".addrsig") || !strcmp(d, ".addrsig_sym") || !strcmp(d, ".file_info")) {
        P += strlen(P);
        return;
    }
    if (!strcmp(d, ".intel_syntax")) {
        as_error("Intel syntax is not supported (use AT&T syntax)");
        return;
    }
    as_error("unknown directive '%s'", d);
}

/* ---- statements ------------------------------------------------------------------------------- */
static void define_label(char *name) {
    Sym *s = get_sym(name);
    if (s->defined && !s->is_common) {
        as_error("symbol '%s' is already defined", name);
        return;
    }
    s->is_common = 0;
    s->defined = 1;
    s->sec = A->cur;
    s->value = cur_off();
    s->line = A->line;
}

static void statement(char *line) {
    P = line;
    for (;;) {
        skip_ws();
        if (!*P) return;
        if (isdigit((unsigned char)*P)) {
            const char *q = P;
            while (isdigit((unsigned char)*q)) q++;
            if (*q == ':' && q - P == 1) {
                int d = *P - '0';
                char name[32];
                snprintf(name, sizeof name, ".L.num.%d.%d", d, A->numlabel[d]++);
                P = q + 1;
                define_label(name);
                continue;
            }
        }
        /* label: */
        const char *s = P;
        if (sym_start((unsigned char)*P) || *P == '"') {
            char *name = read_name();
            skip_ws();
            if (name && *P == ':') {
                P++;
                define_label(name);
                continue;
            }
            if (name && *P == '=') {
                /* sym = expr */
                P++;
                Expr e;
                if (parse_expr(&e)) {
                    fold_expr(&e);
                    Sym *sy = get_sym(name);
                    if (!e.add && !e.sub) {
                        sy->is_abs = 1;
                        sy->is_set = 1;
                        sy->value = (uint64_t)e.c;
                        sy->defined = 1;
                    } else as_error("unsupported assignment");
                }
                return;
            }
            P = s;
        }
        break;
    }
    skip_ws();
    if (*P == '.') {
        char *d = read_name();
        if (!d) return;
        directive(d);
        skip_ws();
        if (*P) as_error("junk at end of line: '%s'", P);
        return;
    }
    char *mn = read_name();
    if (!mn) {
        as_error("syntax error near '%s'", P);
        return;
    }
    int rep = 0;
    for (int k = 0; k < 2; k++) {
        if (!strcmp(mn, "rep") || !strcmp(mn, "repe") || !strcmp(mn, "repz")) rep = 0xf3;
        else if (!strcmp(mn, "repne") || !strcmp(mn, "repnz")) rep = 0xf2;
        else if (!strcmp(mn, "lock")) rep = 0xf0;
        else break;
        skip_ws();
        if (*P == ';') P++;
        mn = read_name();
        if (!mn) {
            as_error("expected an instruction after prefix");
            return;
        }
    }
    Op ops[4];
    int n = 0;
    skip_ws();
    while (*P) {
        if (n == 4) {
            as_error("too many operands");
            return;
        }
        if (!parse_operand(&ops[n])) return;
        n++;
        skip_ws();
        if (*P == ',') {
            P++;
            continue;
        }
        if (*P) {
            as_error("junk after operand: '%s'", P);
            return;
        }
    }
    instruction(mn, ops, n, rep);
}

/* split the source into statements: newlines and ';', minus comments */
static void assemble_text(const char *src, size_t len) {
    StrBuf line = {0};
    A->line = 1;
    size_t i = 0;
    while (i <= len) {
        int c = i < len ? (unsigned char)src[i] : '\n';
        if (c == '"') {
            /* copy a string literal verbatim */
            sb_putc(&line, c);
            i++;
            while (i < len && src[i] != '"' && src[i] != '\n') {
                if (src[i] == '\\' && i + 1 < len) sb_putc(&line, src[i++]);
                sb_putc(&line, src[i++]);
            }
            if (i < len && src[i] == '"') sb_putc(&line, src[i++]);
            continue;
        }
        if (c == '/' && i + 1 < len && src[i + 1] == '*') {
            i += 2;
            while (i + 1 < len && !(src[i] == '*' && src[i + 1] == '/')) {
                if (src[i] == '\n') A->line++;
                i++;
            }
            i += 2;
            sb_putc(&line, ' ');
            continue;
        }
        if (c == '#' || (c == '/' && i + 1 < len && src[i + 1] == '/')) {
            while (i < len && src[i] != '\n') i++;
            continue;
        }
        if (c == '\n' || c == ';') {
            sb_putc(&line, 0);
            line.len--;
            if (line.len) statement(line.p);
            line.len = 0;
            if (line.p) line.p[0] = 0;
            if (c == '\n') A->line++;
            i++;
            continue;
        }
        sb_putc(&line, c);
        i++;
    }
    sb_free(&line);
}

/* ---- resolving fixups and writing the object ------------------------------------------------ */
static void add_rel(Section *s, uint64_t off, Sym *sym, Section *secsym, int type, int64_t addend) {
    if (s->nrels == s->caprels) {
        s->caprels = s->caprels ? s->caprels * 2 : 64;
        s->rels = xrealloc(s->rels, sizeof(struct ARel) * s->caprels);
    }
    struct ARel *r = &s->rels[s->nrels++];
    r->off = off;
    r->sym = sym;
    r->secsym = secsym;
    r->type = type;
    r->addend = addend;
}

static int is_local_label(Sym *s) { return !strncmp(s->name, ".L", 2); }

static void finalize_binding(Sym *s) {
    if (s->weak_decl) s->bind = STB_WEAK;
    else if (s->global_decl || (!s->defined && !s->is_abs)) s->bind = STB_GLOBAL;
    else s->bind = STB_LOCAL;
}

static void patch(Section *s, uint64_t off, int size, int64_t v) {
    for (int i = 0; i < size; i++) s->data.p[off + i] = (char)(v >> (8 * i));
}

static void resolve_fixups(void) {
    for (int i = 0; i < A->nfix; i++) {
        Fixup *f = &A->fix[i];
        A->line = f->line;
        Expr e = f->e;
        fold_expr(&e);
        if (e.sub) {
            /* a - b with b in this section: PC-relative to b */
            if (e.sub->defined && e.sub->sec == f->sec && e.add && !f->pcrel) {
                int64_t c = e.c + (int64_t)(f->off - e.sub->value);
                Sym *a = e.add;
                if (a->defined && a->sec == f->sec) {
                    patch(f->sec, f->off, f->size, c + (int64_t)a->value - (int64_t)f->off);
                    continue;
                }
                int type = f->size == 8 ? R_X86_64_PC64 : R_X86_64_PC32;
                if (a->defined && a->sec && (is_local_label(a) || a->bind == STB_LOCAL))
                    add_rel(f->sec, f->off, NULL, a->sec, type, c + (int64_t)a->value);
                else
                    add_rel(f->sec, f->off, a, NULL, type, c);
                if (a) a->used = 1;
                continue;
            }
            as_error("cannot represent a difference of symbols from different sections");
            continue;
        }
        Sym *a = e.add;
        if (!a) {
            patch(f->sec, f->off, f->size, e.c);
            continue;
        }
        if (a->is_set && a->is_abs) {
            patch(f->sec, f->off, f->size, e.c + (int64_t)a->value);
            continue;
        }
        if (f->pcrel) {
            int64_t addend = e.c - f->size - f->extra;
            if (a->defined && a->sec == f->sec && !a->is_common && a->bind == STB_LOCAL) {
                int64_t v = (int64_t)a->value + addend - (int64_t)f->off;
                patch(f->sec, f->off, f->size, v);
                continue;
            }
            int type = f->is_call ? R_X86_64_PLT32 : R_X86_64_PC32;
            if (a->defined && a->sec && a->bind == STB_LOCAL && !a->is_common)
                add_rel(f->sec, f->off, NULL, a->sec, R_X86_64_PC32, addend + (int64_t)a->value);
            else
                add_rel(f->sec, f->off, a, NULL, type, addend);
            continue;
        }
        int type;
        if (f->size == 8) type = R_X86_64_64;
        else if (f->size == 4) type = f->is_signed ? R_X86_64_32S : R_X86_64_32;
        else if (f->size == 2) type = R_X86_64_16;
        else type = R_X86_64_8;
        if (a->defined && a->sec && a->bind == STB_LOCAL && !a->is_common)
            add_rel(f->sec, f->off, NULL, a->sec, type, e.c + (int64_t)a->value);
        else if (a->is_abs && a->defined)
            patch(f->sec, f->off, f->size, e.c + (int64_t)a->value);
        else
            add_rel(f->sec, f->off, a, NULL, type, e.c);
    }
}

static void write_object(StrBuf *out) {
    /* section numbering: 0 null, content sections, rela sections, symtab, strtab, shstrtab */
    StrBuf shstr = {0}, str = {0};
    sb_putc(&shstr, 0);
    sb_putc(&str, 0);
    int nsh = 1;
    for (int i = 0; i < A->nsecs; i++) A->secs[i]->index = nsh++;
    int nrela = 0;
    for (int i = 0; i < A->nsecs; i++)
        if (A->secs[i]->nrels) nrela++;
    int rela_first = nsh;
    nsh += nrela;
    int symtab_idx = nsh++, strtab_idx = nsh++, shstrtab_idx = nsh++;

    /* symbols: null, file, section symbols, locals, then globals */
    int nsym_cap = A->nsyms + A->nsecs + 3;
    Elf64_Sym *syms = xcalloc(nsym_cap, sizeof(Elf64_Sym));
    int ns = 1;
    {
        Elf64_Sym *fs = &syms[ns++];
        fs->st_name = (uint32_t)str.len;
        sb_add(&str, A->srcname, strlen(A->srcname) + 1);
        fs->st_info = ELF64_ST_INFO(STB_LOCAL, STT_FILE);
        fs->st_shndx = SHN_ABS;
    }
    for (int i = 0; i < A->nsecs; i++) {
        Elf64_Sym *s = &syms[ns];
        A->secs[i]->symidx = ns++;
        s->st_info = ELF64_ST_INFO(STB_LOCAL, STT_SECTION);
        s->st_shndx = (uint16_t)A->secs[i]->index;
    }
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < A->nsyms; i++) {
            Sym *y = A->symlist[i];
            if (is_local_label(y) && y->bind == STB_LOCAL) continue;
            if (y->is_set && y->is_abs && !y->global_decl) continue;
            if (!y->defined && !y->used && !y->global_decl && !y->weak_decl) continue;
            int local = y->bind == STB_LOCAL;
            if ((pass == 0) != local) continue;
            Elf64_Sym *s = &syms[ns];
            y->index = ns++;
            s->st_name = (uint32_t)str.len;
            sb_add(&str, y->name, strlen(y->name) + 1);
            s->st_info = ELF64_ST_INFO(y->bind, y->type);
            s->st_size = y->size;
            if (y->is_common) {
                s->st_shndx = SHN_COMMON;
                s->st_value = y->value;
            } else if (y->is_abs && !y->sec) {
                s->st_shndx = SHN_ABS;
                s->st_value = y->value;
            } else if (y->defined && y->sec) {
                s->st_shndx = (uint16_t)y->sec->index;
                s->st_value = y->value;
            } else {
                s->st_shndx = SHN_UNDEF;
            }
        }
        if (pass == 0) {
            /* first global index */
            syms[0].st_size = 0;
        }
    }
    int first_global = ns;
    for (int i = 1; i < ns; i++)
        if (ELF64_ST_BIND(syms[i].st_info) != STB_LOCAL) {
            first_global = i;
            break;
        }

    /* section names */
    uint32_t *name_off = xcalloc(nsh, sizeof(uint32_t));
    for (int i = 0; i < A->nsecs; i++) {
        name_off[A->secs[i]->index] = (uint32_t)shstr.len;
        sb_add(&shstr, A->secs[i]->name, strlen(A->secs[i]->name) + 1);
    }
    int ri = rela_first;
    for (int i = 0; i < A->nsecs; i++) {
        if (!A->secs[i]->nrels) continue;
        name_off[ri++] = (uint32_t)shstr.len;
        sb_puts(&shstr, ".rela");
        sb_add(&shstr, A->secs[i]->name, strlen(A->secs[i]->name) + 1);
    }
    name_off[symtab_idx] = (uint32_t)shstr.len;
    sb_add(&shstr, ".symtab", 8);
    name_off[strtab_idx] = (uint32_t)shstr.len;
    sb_add(&shstr, ".strtab", 8);
    name_off[shstrtab_idx] = (uint32_t)shstr.len;
    sb_add(&shstr, ".shstrtab", 10);

    /* layout */
    Elf64_Shdr *sh = xcalloc(nsh, sizeof(Elf64_Shdr));
    StrBuf body = {0};
    uint64_t pos = sizeof(Elf64_Ehdr);
#define ALIGN_BODY(a)                                                   \
    do {                                                                \
        while ((pos + body.len) % (a)) sb_putc(&body, 0);               \
    } while (0)
    for (int i = 0; i < A->nsecs; i++) {
        Section *s = A->secs[i];
        Elf64_Shdr *h = &sh[s->index];
        h->sh_name = name_off[s->index];
        h->sh_type = s->type;
        h->sh_flags = s->flags;
        h->sh_addralign = s->align;
        h->sh_entsize = s->entsize;
        if (s->type == SHT_NOBITS) {
            ALIGN_BODY(s->align > 16 ? 16 : s->align);
            h->sh_offset = pos + body.len;
            h->sh_size = s->size;
            continue;
        }
        ALIGN_BODY(s->align > 16 ? 16 : (s->align ? s->align : 1));
        h->sh_offset = pos + body.len;
        h->sh_size = s->data.len;
        if (s->data.len) sb_add(&body, s->data.p, s->data.len);
    }
    ri = rela_first;
    for (int i = 0; i < A->nsecs; i++) {
        Section *s = A->secs[i];
        if (!s->nrels) continue;
        Elf64_Shdr *h = &sh[ri];
        ALIGN_BODY(8);
        h->sh_name = name_off[ri];
        h->sh_type = SHT_RELA;
        h->sh_flags = SHF_INFO_LINK;
        h->sh_offset = pos + body.len;
        h->sh_size = (uint64_t)s->nrels * sizeof(Elf64_Rela);
        h->sh_link = (uint32_t)symtab_idx;
        h->sh_info = (uint32_t)s->index;
        h->sh_addralign = 8;
        h->sh_entsize = sizeof(Elf64_Rela);
        for (int k = 0; k < s->nrels; k++) {
            struct ARel *r = &s->rels[k];
            Elf64_Rela rel;
            int symi = r->sym ? r->sym->index : r->secsym->symidx;
            rel.r_offset = r->off;
            rel.r_info = ELF64_R_INFO(symi, r->type);
            rel.r_addend = r->addend;
            sb_add(&body, &rel, sizeof rel);
        }
        ri++;
    }
    ALIGN_BODY(8);
    sh[symtab_idx].sh_name = name_off[symtab_idx];
    sh[symtab_idx].sh_type = SHT_SYMTAB;
    sh[symtab_idx].sh_offset = pos + body.len;
    sh[symtab_idx].sh_size = (uint64_t)ns * sizeof(Elf64_Sym);
    sh[symtab_idx].sh_link = (uint32_t)strtab_idx;
    sh[symtab_idx].sh_info = (uint32_t)first_global;
    sh[symtab_idx].sh_addralign = 8;
    sh[symtab_idx].sh_entsize = sizeof(Elf64_Sym);
    sb_add(&body, syms, (size_t)ns * sizeof(Elf64_Sym));
    sh[strtab_idx].sh_name = name_off[strtab_idx];
    sh[strtab_idx].sh_type = SHT_STRTAB;
    sh[strtab_idx].sh_offset = pos + body.len;
    sh[strtab_idx].sh_size = str.len;
    sh[strtab_idx].sh_addralign = 1;
    sb_add(&body, str.p, str.len);
    sh[shstrtab_idx].sh_name = name_off[shstrtab_idx];
    sh[shstrtab_idx].sh_type = SHT_STRTAB;
    sh[shstrtab_idx].sh_offset = pos + body.len;
    sh[shstrtab_idx].sh_size = shstr.len;
    sh[shstrtab_idx].sh_addralign = 1;
    sb_add(&body, shstr.p, shstr.len);
    ALIGN_BODY(8);
    uint64_t shoff = pos + body.len;

    Elf64_Ehdr eh;
    memset(&eh, 0, sizeof eh);
    memcpy(eh.e_ident, "\177ELF", 4);
    eh.e_ident[4] = 2;  /* 64-bit */
    eh.e_ident[5] = 1;  /* little endian */
    eh.e_ident[6] = 1;  /* version */
    eh.e_type = ET_REL;
    eh.e_machine = EM_X86_64;
    eh.e_version = EV_CURRENT;
    eh.e_shoff = shoff;
    eh.e_ehsize = sizeof(Elf64_Ehdr);
    eh.e_shentsize = sizeof(Elf64_Shdr);
    eh.e_shnum = (uint16_t)nsh;
    eh.e_shstrndx = (uint16_t)shstrtab_idx;
    sb_add(out, &eh, sizeof eh);
    sb_add(out, body.p, body.len);
    sb_add(out, sh, (size_t)nsh * sizeof(Elf64_Shdr));
    sb_free(&body);
    sb_free(&shstr);
    sb_free(&str);
    free(sh);
    free(syms);
    free(name_off);
#undef ALIGN_BODY
}

int assemble(const char *src, size_t len, const char *srcname, StrBuf *out) {
    Asm as;
    memset(&as, 0, sizeof as);
    Asm *saved = A;
    A = &as;
    as.srcname = srcname;
    uint32_t t;
    uint64_t fl;
    default_section_kind(".text", &t, &fl);
    as.cur = get_section(".text", t, fl);
    default_section_kind(".data", &t, &fl);
    get_section(".data", t, fl);
    default_section_kind(".bss", &t, &fl);
    get_section(".bss", t, fl);
    assemble_text(src, len);
    for (int i = 0; i < as.nsyms; i++) finalize_binding(as.symlist[i]);
    for (int i = 0; i < as.nsyms; i++) {
        Sym *s = as.symlist[i];
        if (!s->defined && is_local_label(s) && s->used) {
            fprintf(stderr, "%s: error: undefined local label '%s'\n", srcname, s->name);
            as.errors++;
        }
    }
    if (!as.errors) resolve_fixups();
    if (!as.errors) write_object(out);
    int errors = as.errors;
    for (int i = 0; i < as.nsecs; i++) {
        sb_free(&as.secs[i]->data);
        free(as.secs[i]->rels);
        free(as.secs[i]->name);
        free(as.secs[i]);
    }
    for (int i = 0; i < as.nsyms; i++) {
        free(as.symlist[i]->name);
        free(as.symlist[i]);
    }
    free(as.secs);
    free(as.symlist);
    free(as.fix);
    hm_free(&as.syms);
    A = saved;
    return errors;
}

/* ---- the "as" command ---------------------------------------------------------------- */
int as_main(int argc, char **argv) {
    progname = "as";
    const char *out = "a.out", *in = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-o") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(argv[i], "--64") || !strcmp(argv[i], "-g") || !strcmp(argv[i], "--gstabs") ||
                 !strcmp(argv[i], "-W") || !strcmp(argv[i], "-v") || !strcmp(argv[i], "-Qy"))
            ;
        else if (!strcmp(argv[i], "--version")) {
            printf("kern36 as (x86-64, AT&T syntax, ELF64)\n");
            return 0;
        } else if (argv[i][0] == '-' && argv[i][1]) {
            fprintf(stderr, "as: unknown option %s\nusage: as [-o file.o] [file.s]\n", argv[i]);
            return 1;
        } else if (in) {
            fprintf(stderr, "as: only one input file is supported\n");
            return 1;
        } else in = argv[i];
    }
    if (!in) in = "-";
    size_t len;
    char *src = read_file(in, &len);
    if (!src) {
        fprintf(stderr, "as: cannot read %s\n", in);
        return 1;
    }
    StrBuf obj = {0};
    int errs = assemble(src, len, strcmp(in, "-") ? in : "<stdin>", &obj);
    free(src);
    if (errs) return 1;
    if (write_file(out, obj.p, obj.len) < 0) {
        fprintf(stderr, "as: cannot write %s\n", out);
        return 1;
    }
    sb_free(&obj);
    return 0;
}
