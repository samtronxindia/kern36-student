#!/usr/bin/env python3
"""gen.py SEED - print a random C program without undefined behaviour.

The program uses globals, arrays, structs (with bit-fields), unions, pointers, all the
integer types, doubles, loops, switch, goto, function calls with mixed argument types,
structs by value, and prints a checksum of everything at the end, so two compilers that
disagree anywhere produce different output.

No undefined behaviour:
  - signed +, -, *, /, %, <<, >> go through safe_* helpers that return the left operand
    when the operation would overflow (or divide by zero, or shift out of range);
  - unsigned arithmetic is always defined; shift counts are masked;
  - array indices are reduced modulo the array length (through an unsigned value);
  - pointers only point at existing objects;
  - expressions have no side effects; assignments, ++ and calls are statements, so the
    unspecified order of evaluation does not matter;
  - double -> integer conversions are guarded to be in range; no NaN is printed;
  - loops have constant bounds; recursion depth is bounded.
"""
import random, sys

seed = int(sys.argv[1]) if len(sys.argv) > 1 else 1
R = random.Random(seed)

INT_TYPES = [
    ('signed char', 1, True), ('unsigned char', 1, False), ('short', 2, True), ('unsigned short', 2, False),
    ('int', 4, True), ('unsigned', 4, False), ('long', 8, True), ('unsigned long', 8, False),
    ('long long', 8, True), ('unsigned long long', 8, False), ('char', 1, True), ('_Bool', 1, False),
]
TNAMES = [t[0] for t in INT_TYPES]
INFO = {t[0]: t for t in INT_TYPES}

def mangle(t):
    return t.replace(' ', '_')

def rank(t):
    return {'_Bool': 0, 'char': 1, 'signed char': 1, 'unsigned char': 1, 'short': 2, 'unsigned short': 2,
            'int': 3, 'unsigned': 3, 'long': 4, 'unsigned long': 4, 'long long': 5,
            'unsigned long long': 5}[t]

def promote(t):
    if rank(t) < 3:
        return 'int'
    return t

def common(a, b):
    a, b = promote(a), promote(b)
    if a == b:
        return a
    sa, sb = INFO[a][2], INFO[b][2]
    if sa == sb:
        return a if rank(a) >= rank(b) else b
    u, s = (a, b) if not sa else (b, a)
    if rank(u) >= rank(s):
        return u
    if INFO[s][1] > INFO[u][1]:
        return s
    return {'int': 'unsigned', 'long': 'unsigned long', 'long long': 'unsigned long long'}[s]

def lit(t):
    size, signed = INFO[t][1], INFO[t][2]
    if t == '_Bool':
        return str(R.randint(0, 1))
    choice = R.random()
    bits = size * 8
    if choice < 0.3:
        v = R.randint(0, 20)
    elif choice < 0.5:
        v = R.choice([0, 1, 2, 7, 127, 128, 255, 256, 32767, 65535, 2**31 - 1, 2**31, 2**32 - 1, 2**63 - 1])
    else:
        v = R.getrandbits(bits)
    if signed:
        v &= (1 << (bits - 1)) - 1
        if R.random() < 0.4:
            v = -v
    else:
        v &= (1 << bits) - 1
    if signed:
        if size == 8:
            return '(%s)%dLL' % (t, v) if v >= 0 else '(%s)(%dLL - 1)' % (t, v + 1)
        return '(%s)%d' % (t, v)
    return '(%s)%dULL' % (t, v)

class Ctx:
    def __init__(self):
        self.vars = []          # (name, type) assignable integer lvalues
        self.ro = []            # (name, type) read-only (loop counters)
        self.dvars = []         # double lvalues
        self.arrays = []        # (name, elemtype, length)
        self.ptrs = []          # (name, pointee type) pointer variables (always valid)

G = Ctx()
funcs = []                       # (name, rettype, [paramtypes])
structs = []                     # (name, [(field, type, bits or None)])
lines = []
uid = [0]

def new_name(p):
    uid[0] += 1
    return '%s%d' % (p, uid[0])

def int_expr(ctx, depth, want=None):
    """returns (code, type)"""
    r = R.random()
    if depth <= 0 or r < 0.25:
        k = R.random()
        if (ctx.vars or ctx.ro) and k < 0.55:
            n, t = R.choice(ctx.vars + ctx.ro)
            return n, t
        if ctx.arrays and k < 0.7:
            n, t, ln = R.choice(ctx.arrays)
            i, it = int_expr(ctx, 0)
            return '%s[(unsigned long)(%s) %% %du]' % (n, i, ln), t
        if ctx.ptrs and k < 0.8:
            n, t = R.choice(ctx.ptrs)
            return '(*%s)' % n, t
        if structs and k < 0.9 and G.svars:
            sv, sname = R.choice(G.svars)
            fields = dict((s[0], s[1]) for s in structs)[sname]
            f = R.choice(fields)
            return '%s.%s' % (sv, f[0]), f[1]
        t = R.choice(TNAMES)
        return lit(t), t
    if r < 0.31:
        x = extra_int_leaf(ctx)
        if x: return x
    if r < 0.35:
        op = R.choice(['-', '~', '!', '+'])
        e, t = int_expr(ctx, depth - 1)
        pt = promote(t)
        if op == '-':
            if INFO[pt][2]:
                return 'safe_neg_%s(%s)' % (mangle(pt), e), pt
            return '(-%s)' % e, pt
        if op == '!':
            return '(!%s)' % e, 'int'
        return '(%s%s)' % (op, e), pt
    if r < 0.45:
        e, t = int_expr(ctx, depth - 1)
        nt = R.choice(TNAMES)
        return '((%s)%s)' % (nt, e), nt
    if r < 0.55:
        c, _ = int_expr(ctx, depth - 1)
        a, ta = int_expr(ctx, depth - 1)
        b, tb = int_expr(ctx, depth - 1)
        return '(%s ? %s : %s)' % (c, a, b), common(ta, tb)
    if r < 0.62 and ctx.dvars:
        # a guarded double -> int conversion
        d = dbl_expr(ctx, depth - 1)
        return 'd2i(%s)' % d, 'int'
    if r < 0.66 and structs and G.svars:
        sv, sname = R.choice(G.svars)
        return 'sum_%s(%s)' % (sname, sv), 'long'
    a, ta = int_expr(ctx, depth - 1)
    b, tb = int_expr(ctx, depth - 1)
    op = R.choice(['+', '-', '*', '/', '%', '<<', '>>', '&', '|', '^', '<', '<=', '>', '>=', '==', '!=', '&&', '||'])
    if op in ('<', '<=', '>', '>=', '==', '!=', '&&', '||'):
        return '(%s %s %s)' % (a, op, b), 'int'
    if op in ('<<', '>>'):
        pt = promote(ta)
        bits = INFO[pt][1] * 8
        if INFO[pt][2]:
            return 'safe_%s_%s(%s, %s)' % ('shl' if op == '<<' else 'shr', mangle(pt), a, b), pt
        return '(%s %s ((%s) & %d))' % (a, op, b, bits - 1), pt
    ct = common(ta, tb)
    if op in ('&', '|', '^'):
        return '(%s %s %s)' % (a, op, b), ct
    if INFO[ct][2]:
        name = {'+': 'add', '-': 'sub', '*': 'mul', '/': 'div', '%': 'mod'}[op]
        return 'safe_%s_%s(%s, %s)' % (name, mangle(ct), a, b), ct
    if op in ('/', '%'):
        return 'safe_udiv_%s(%s, %s, %d)' % (mangle(ct), a, b, op == '%'), ct
    return '(%s %s %s)' % (a, op, b), ct

def dbl_expr(ctx, depth):
    r = R.random()
    if depth <= 0 or r < 0.3:
        if ctx.dvars and R.random() < 0.6:
            return R.choice(ctx.dvars)
        return repr(R.choice([0.5, 1.25, -2.75, 3.0, 100.125, 1e-3, 7.5e5]))
    if r < 0.5:
        e, t = int_expr(ctx, depth - 1)
        return '((double)%s)' % e
    a = dbl_expr(ctx, depth - 1)
    b = dbl_expr(ctx, depth - 1)
    op = R.choice(['+', '-', '*'])
    return 'clampd(%s %s %s)' % (a, op, b)

def extra_int_leaf(ctx):
    """leaves that go through pointers to structs and arrays of structs"""
    k = R.random()
    if G.sptrs and k < 0.4:
        p, sname = R.choice(G.sptrs)
        f = R.choice(dict((s[0], s[1]) for s in structs)[sname])
        return '%s->%s' % (p, f[0]), f[1]
    if G.sarrs and k < 0.8:
        a, sname, ln = R.choice(G.sarrs)
        f = R.choice(dict((s[0], s[1]) for s in structs)[sname])
        i, _ = int_expr(ctx, 0)
        return '%s[(unsigned long)(%s) %% %du].%s' % (a, i, ln, f[0]), f[1]
    if G.fvars:
        return 'f2i(%s)' % R.choice(G.fvars), 'int'
    return None

def emit(ind, s):
    lines.append('    ' * ind + s)

UNS = ('unsigned', 'unsigned long', 'unsigned long long')

def assign_stmt(ctx, ind):
    k = R.random()
    if k < 0.15:
        x = R.random()
        if G.sptrs and x < 0.3:
            p, sname = R.choice(G.sptrs)
            f = R.choice(dict((s[0], s[1]) for s in structs)[sname])
            e, _ = int_expr(ctx, 3)
            emit(ind, '%s->%s = %s;' % (p, f[0], e))
            if f[1] in UNS and f[2] is None: emit(ind, '%s->%s%s;' % (p, f[0], R.choice(['++', '--'])))
            return
        if G.sarrs and x < 0.6:
            a, sname, ln = R.choice(G.sarrs)
            f = R.choice(dict((s[0], s[1]) for s in structs)[sname])
            i, _ = int_expr(ctx, 1)
            e, _ = int_expr(ctx, 3)
            idx = '%s[(unsigned long)(%s) %% %du].%s' % (a, i, ln, f[0])
            if f[1] in UNS and R.random() < 0.5:
                emit(ind, '%s %s= (%s)(%s);' % (idx, R.choice(['+', '-', '*', '^']), f[1], e))
            else:
                emit(ind, '%s = %s;' % (idx, e))
            return
        if G.sarrs and x < 0.7:
            a, sname, ln = R.choice(G.sarrs)
            emit(ind, '%s[%d] = %s[%d];' % (a, R.randint(0, ln - 1), a, R.randint(0, ln - 1)))
            return
        if G.fvars and x < 0.85:
            v = R.choice(G.fvars)
            emit(ind, '%s = clampf(%s %s (float)(%s));' % (v, R.choice(G.fvars), R.choice(['+', '-', '*']), dbl_expr(ctx, 2)))
            return
        if x < 0.95 and ctx.vars:
            n, t = R.choice(ctx.vars)
            args = []
            fmt = ''
            for _ in range(R.randint(0, 9)):
                if R.random() < 0.4:
                    fmt += 'd'; args.append(dbl_expr(ctx, 1))
                elif R.random() < 0.5:
                    fmt += 'l'; args.append('(long)(%s)' % int_expr(ctx, 1)[0])
                else:
                    fmt += 'i'; args.append('(int)(%s)' % int_expr(ctx, 1)[0])
            emit(ind, '%s = (%s)vsum("%s"%s);' % (n, t, fmt, ''.join(', ' + a for a in args)))
            return
        if ctx.vars:
            n, t = R.choice(ctx.vars)
            i, _ = int_expr(ctx, 1)
            a, _ = int_expr(ctx, 2)
            b, _ = int_expr(ctx, 2)
            emit(ind, '%s = (%s)ftab[(unsigned)(%s) %% 4]((long)(%s), (long)(%s));' % (n, t, i, a, b))
            return
    if ctx.dvars and k < 0.12:
        v = R.choice(ctx.dvars)
        emit(ind, '%s = %s;' % (v, dbl_expr(ctx, 3)))
        return
    if ctx.arrays and k < 0.3:
        n, t, ln = R.choice(ctx.arrays)
        i, _ = int_expr(ctx, 1)
        e, _ = int_expr(ctx, 3)
        emit(ind, '%s[(unsigned long)(%s) %% %du] = %s;' % (n, i, ln, e))
        return
    if ctx.ptrs and k < 0.38:
        n, t = R.choice(ctx.ptrs)
        e, _ = int_expr(ctx, 3)
        emit(ind, '*%s = %s;' % (n, e))
        return
    if G.svars and k < 0.48:
        sv, sname = R.choice(G.svars)
        fields = dict((s[0], s[1]) for s in structs)[sname]
        f = R.choice(fields)
        e, _ = int_expr(ctx, 3)
        if R.random() < 0.3:
            emit(ind, '%s.%s %s= %s;' % (sv, f[0], R.choice(['^', '|', '&']), e))
        else:
            emit(ind, '%s.%s = %s;' % (sv, f[0], e))
        return
    if not ctx.vars:
        return
    n, t = R.choice(ctx.vars)
    e, _ = int_expr(ctx, 4)
    if t not in ('unsigned', 'unsigned long', 'unsigned long long') or R.random() < 0.5:
        emit(ind, '%s = %s;' % (n, e))
        if not INFO[t][2] and R.random() < 0.2:
            emit(ind, '%s%s;' % (n, R.choice(['++', '--'])))
    else:
        # the operand converted to the variable's (unsigned, unpromoted) type: no overflow
        emit(ind, '%s %s= (%s)(%s);' % (n, R.choice(['+', '-', '*', '^', '|', '&', '<<', '>>']) .replace('<<=', '<<='), t, e)
             if False else '%s %s= (%s)(%s);' % (n, R.choice(['+', '-', '*', '^', '|', '&']), t, e))
        if R.random() < 0.3:
            emit(ind, '%s%s;' % (n, R.choice(['++', '--'])))

def call_stmt(ctx, ind, upto):
    cands = [f for f in funcs[:upto]]
    if not cands or not ctx.vars:
        return
    name, rt, params = R.choice(cands)
    args = []
    for p in params:
        if p == 'double':
            args.append(dbl_expr(ctx, 2))
        elif p.startswith('struct'):
            sv = [s for s in G.svars if 'struct ' + s[1] == p]
            args.append(sv[0][0] if sv else '(%s){0}' % p)
        else:
            args.append(int_expr(ctx, 2)[0])
    call = '%s(%s)' % (name, ', '.join(args))
    if rt == 'void':
        emit(ind, call + ';')
    elif rt.startswith('struct'):
        sv = [s for s in G.svars if 'struct ' + s[1] == rt]
        if sv:
            emit(ind, '%s = %s;' % (sv[0][0], call))
        else:
            emit(ind, '(void)%s;' % call)
    elif rt == 'double':
        if ctx.dvars:
            emit(ind, '%s = clampd(%s);' % (R.choice(ctx.dvars), call))
    else:
        n, t = R.choice(ctx.vars)
        emit(ind, '%s = %s;' % (n, call))

def block(ctx, ind, depth, fidx):
    for _ in range(R.randint(1, 5)):
        k = R.random()
        if depth > 0 and k < 0.12:
            c, _ = int_expr(ctx, 3)
            emit(ind, 'if (%s) {' % c)
            block(ctx, ind + 1, depth - 1, fidx)
            if R.random() < 0.5:
                emit(ind, '} else {')
                block(ctx, ind + 1, depth - 1, fidx)
            emit(ind, '}')
        elif depth > 0 and k < 0.22:
            i = new_name('i')
            emit(ind, 'for (int %s = 0; %s < %d; %s++) {' % (i, i, R.randint(1, 6), i))
            inner = Ctx()
            inner.vars = ctx.vars
            inner.ro = ctx.ro + [(i, 'int')]
            inner.dvars, inner.arrays, inner.ptrs = ctx.dvars, ctx.arrays, ctx.ptrs
            block(inner, ind + 1, depth - 1, fidx)
            if R.random() < 0.2:
                c, _ = int_expr(inner, 2)
                emit(ind + 1, 'if (%s) %s;' % (c, R.choice(['break', 'continue'])))
            emit(ind, '}')
        elif depth > 0 and k < 0.28:
            w = new_name('w')
            emit(ind, '{ int %s = %d;' % (w, R.randint(1, 5)))
            emit(ind, 'while (%s-- > 0) {' % w)
            block(ctx, ind + 1, depth - 1, fidx)
            emit(ind, '} }')
        elif depth > 0 and k < 0.34:
            c, t = int_expr(ctx, 2)
            emit(ind, 'switch (%s) {' % c)
            used = set()
            for _ in range(R.randint(1, 4)):
                v = R.randint(-3, 10)
                if v in used:
                    continue
                used.add(v)
                emit(ind, 'case %d:' % v)
                block(ctx, ind + 1, 0, fidx)
                if R.random() < 0.7:
                    emit(ind + 1, 'break;')
            if R.random() < 0.6:
                emit(ind, 'default:')
                block(ctx, ind + 1, 0, fidx)
            emit(ind, '}')
        elif depth > 0 and k < 0.38:
            emit(ind, 'do {')
            block(ctx, ind + 1, 0, fidx)
            emit(ind, '} while (0);')
        elif k < 0.48:
            call_stmt(ctx, ind, fidx)
        elif k < 0.53 and ctx.vars:
            l = new_name('L')
            c, _ = int_expr(ctx, 2)
            emit(ind, 'if (%s) goto %s;' % (c, l))
            assign_stmt(ctx, ind)
            emit(ind, '%s:;' % l)
        else:
            assign_stmt(ctx, ind)

def gen_struct():
    name = new_name('S')
    fields = []
    for _ in range(R.randint(1, 6)):
        t = R.choice(TNAMES)
        f = new_name('f')
        bits = None
        if t not in ('_Bool',) and INFO[t][1] <= 4 and R.random() < 0.35 and t not in ('char',):
            bits = R.randint(1, INFO[t][1] * 8)
        if t == '_Bool' and R.random() < 0.3:
            bits = 1
        fields.append((f, t, bits))
    structs.append((name, fields))
    body = ' '.join('%s %s%s;' % (t, f, (' : %d' % b) if b else '') for f, t, b in fields)
    lines.append('struct %s { %s };' % (name, body))
    # a pure function summing the fields (struct passed by value)
    lines.append('static long sum_%s(struct %s s) { return 0%s; }' % (
        name, name, ''.join(' + (long)s.%s' % f for f, t, b in fields)))
    return name

def main():
    prelude = r'''#include <stdio.h>
#include <limits.h>
#include <string.h>
static unsigned long crc = 0;
static void mix(unsigned long v) { crc = (crc ^ v) * 1099511628211UL + (crc >> 29); }
static double clampd(double d) { if (d != d) return 0; if (d > 1e12) return 1e12; if (d < -1e12) return -1e12; return d; }
static int d2i(double d) { if (d != d || d > 2e9 || d < -2e9) return 7; return (int)d; }
static float clampf(float f) { if (f != f) return 0; if (f > 1e6f) return 1e6f; if (f < -1e6f) return -1e6f; return f; }
static int f2i(float f) { if (f != f || f > 1e9f || f < -1e9f) return 3; return (int)f; }
#include <stdarg.h>
static long vsum(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    unsigned long s = 0;
    for (const char *p = fmt; *p; p++) {
        if (*p == 'd') s = s * 31 + (unsigned long)d2i(clampd(va_arg(ap, double)));
        else if (*p == 'l') s = s * 31 + (unsigned long)va_arg(ap, long);
        else s = s * 31 + (unsigned long)va_arg(ap, int);
    }
    va_end(ap);
    return (long)(s >> 1);
}
static long op0(long a, long b) { return (long)((unsigned long)a + (unsigned long)b); }
static long op1(long a, long b) { return (long)((unsigned long)a ^ ((unsigned long)b << 3)); }
static long op2(long a, long b) { return a < b ? a : b; }
static long op3(long a, long b) { return (long)((unsigned long)a * 2654435761u - (unsigned long)b); }
static long (*ftab[4])(long, long) = {op0, op1, op2, &op3};
'''
    lines.append(prelude)
    # safe arithmetic helpers for each signed promoted type
    for t, mx, mn in [('int', 'INT_MAX', 'INT_MIN'), ('long', 'LONG_MAX', 'LONG_MIN'), ('long long', 'LLONG_MAX', 'LLONG_MIN')]:
        m = mangle(t)
        bits = 32 if t == 'int' else 64
        lines.append('static %s safe_add_%s(%s a, %s b) { if ((b > 0 && a > %s - b) || (b < 0 && a < %s - b)) return a; return a + b; }' % (t, m, t, t, mx, mn))
        lines.append('static %s safe_sub_%s(%s a, %s b) { if ((b < 0 && a > %s + b) || (b > 0 && a < %s + b)) return a; return a - b; }' % (t, m, t, t, mx, mn))
        lines.append('static %s safe_mul_%s(%s a, %s b) { if (a == 0 || b == 0) return 0; if (a == -1) return b == %s ? a : -b; if (b == -1) return a == %s ? a : -a; '
                     'if (a > 0 ? (b > 0 ? a > %s / b : b < %s / a) : (b > 0 ? a < %s / b : a < %s / b)) return a; return a * b; }' % (t, m, t, t, mn, mn, mx, mn, mn, mx))
        lines.append('static %s safe_div_%s(%s a, %s b) { if (b == 0 || (a == %s && b == -1)) return a; return a / b; }' % (t, m, t, t, mn))
        lines.append('static %s safe_mod_%s(%s a, %s b) { if (b == 0 || (a == %s && b == -1)) return a; return a %% b; }' % (t, m, t, t, mn))
        lines.append('static %s safe_neg_%s(%s a) { if (a == %s) return a; return -a; }' % (t, m, t, mn))
        lines.append('static %s safe_shl_%s(%s a, long long b) { if (b < 0 || b >= %d || a < 0 || a > (%s >> b)) return a; return a << b; }' % (t, m, t, bits, mx))
        lines.append('static %s safe_shr_%s(%s a, long long b) { if (b < 0 || b >= %d) return a; return a >> b; }' % (t, m, t, bits))
    for t in ['unsigned', 'unsigned long', 'unsigned long long']:
        m = mangle(t)
        lines.append('static %s safe_udiv_%s(%s a, %s b, int mod) { if (b == 0) return a; return mod ? a %% b : a / b; }' % (t, m, t, t))
    G.svars = []
    G.sptrs = []
    G.sarrs = []
    G.fvars = []
    # structs and globals
    for _ in range(R.randint(1, 3)):
        gen_struct()
    for _ in range(R.randint(4, 10)):
        t = R.choice(TNAMES)
        n = new_name('g')
        lines.append('%s %s = %s;' % (t, n, lit(t)))
        G.vars.append((n, t))
    for _ in range(R.randint(1, 3)):
        t = R.choice(TNAMES)
        n = new_name('a')
        ln = R.randint(1, 12)
        init = ', '.join(lit(t) for _ in range(R.randint(0, ln)))
        lines.append('%s %s[%d] = {%s};' % (t, n, ln, init))
        G.arrays.append((n, t, ln))
    for _ in range(R.randint(0, 2)):
        n = new_name('d')
        lines.append('double %s = %s;' % (n, repr(R.choice([0.0, 1.5, -3.25, 1e6]))))
        G.dvars.append(n)
    for sname, fields in structs:
        n = new_name('s')
        init = ', '.join(lit(t) if b is None else '%d' % R.randint(0, 1) for f, t, b in fields)
        lines.append('struct %s %s = {%s};' % (sname, n, init))
        G.svars.append((n, sname))
    for sname, fields in structs:
        if R.random() < 0.7:
            n = new_name('sa')
            ln = R.randint(1, 6)
            lines.append('struct %s %s[%d];' % (sname, n, ln))
            G.sarrs.append((n, sname, ln))
            if R.random() < 0.5:
                p = new_name('sp')
                lines.append('struct %s *%s = &%s[%d];' % (sname, p, n, R.randint(0, ln - 1)))
                G.sptrs.append((p, sname))
    for n, sname in G.svars:
        if R.random() < 0.5:
            p = new_name('sp')
            lines.append('struct %s *%s = &%s;' % (sname, p, n))
            G.sptrs.append((p, sname))
    for _ in range(R.randint(0, 2)):
        n = new_name('fl')
        lines.append('float %s = %sf;' % (n, R.choice(['0.5', '-1.25', '3.0', '100.75'])))
        G.fvars.append(n)
    for _ in range(R.randint(0, 2)):
        v, t = R.choice(G.vars)
        n = new_name('p')
        lines.append('%s *%s = &%s;' % (t, n, v))
        G.ptrs.append((n, t))
    if G.arrays:
        a, t, ln = R.choice(G.arrays)
        n = new_name('p')
        lines.append('%s *%s = &%s[%d];' % (t, n, a, R.randint(0, ln - 1)))
        G.ptrs.append((n, t))
    # functions
    nf = R.randint(2, 7)
    for fi in range(nf):
        name = new_name('fn')
        rt = R.choice(TNAMES + ['void', 'double'] + (['struct ' + structs[0][0]] if structs and R.random() < 0.3 else []))
        params = [R.choice(TNAMES + ['double'] + (['struct ' + structs[0][0]] if structs and R.random() < 0.2 else []))
                  for _ in range(R.randint(0, 8))]
        pnames = [new_name('x') for _ in params]
        lines.append('static %s %s(%s) {' % (rt, name, ', '.join('%s %s' % (t, n) for t, n in zip(params, pnames)) or 'void'))
        ctx = Ctx()
        ctx.vars = list(G.vars) + [(n, t) for t, n in zip(params, pnames) if t in INFO]
        ctx.dvars = list(G.dvars) + [n for t, n in zip(params, pnames) if t == 'double']
        ctx.arrays = list(G.arrays)
        ctx.ptrs = list(G.ptrs)
        for t, n in zip(params, pnames):
            if t.startswith('struct'):
                emit(1, 'mix((unsigned long)sum_%s(%s));' % (t[7:], n))
        for _ in range(R.randint(0, 4)):
            t = R.choice(TNAMES)
            n = new_name('l')
            e, _ = int_expr(ctx, 2)
            emit(1, '%s %s = %s;' % (t, n, e))
            ctx.vars.append((n, t))
        if R.random() < 0.3:
            t = R.choice(TNAMES)
            n = new_name('la')
            ln = R.randint(1, 8)
            emit(1, '%s %s[%d] = {%s};' % (t, n, ln, ', '.join(lit(t) for _ in range(R.randint(1, ln)))))
            ctx.arrays.append((n, t, ln))
        if R.random() < 0.4 and ctx.vars:
            v, t = R.choice(ctx.vars)
            n = new_name('lp')
            emit(1, '%s *%s = &%s;' % (t, n, v))
            ctx.ptrs.append((n, t))
        block(ctx, 1, 3, fi)
        for n, t in ctx.vars[len(G.vars):]:
            emit(1, 'mix((unsigned long)%s);' % n)
        if rt == 'void':
            pass
        elif rt == 'double':
            emit(1, 'return %s;' % dbl_expr(ctx, 2))
        elif rt.startswith('struct'):
            sv = [s for s in G.svars if 'struct ' + s[1] == rt][0][0]
            emit(1, 'struct %s r = %s;' % (rt[7:], sv))
            f = structs[0][1][0]
            e, _ = int_expr(ctx, 2)
            emit(1, 'r.%s = %s;' % (f[0], e))
            emit(1, 'return r;')
        else:
            emit(1, 'return %s;' % int_expr(ctx, 3)[0])
        lines.append('}')
        funcs.append((name, rt, params))
    lines.append('int main(void) {')
    ctx = Ctx()
    ctx.vars, ctx.dvars, ctx.arrays, ctx.ptrs = list(G.vars), list(G.dvars), list(G.arrays), list(G.ptrs)
    for _ in range(R.randint(2, 6)):
        call_stmt(ctx, 1, len(funcs))
        block(ctx, 1, 2, len(funcs))
    for n, t in G.vars:
        emit(1, 'mix((unsigned long)%s);' % n)
    for n, t, ln in G.arrays:
        emit(1, 'for (int k = 0; k < %d; k++) mix((unsigned long)%s[k]);' % (ln, n))
    for n, sname in G.svars:
        emit(1, 'mix((unsigned long)sum_%s(%s));' % (sname, n))
    for n, sname, ln in G.sarrs:
        emit(1, 'for (int k = 0; k < %d; k++) mix((unsigned long)sum_%s(%s[k]));' % (ln, sname, n))
    for n in G.dvars:
        emit(1, 'printf("%%.6g\\n", %s);' % n)
    for n in G.fvars:
        emit(1, 'printf("%%.6g\\n", (double)%s);' % n)
    emit(1, 'printf("checksum %lu\\n", crc);')
    emit(1, 'return 0;')
    lines.append('}')
    print('\n'.join(lines))

main()
