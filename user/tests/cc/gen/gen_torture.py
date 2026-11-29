#!/usr/bin/env python3
"""gen_torture.py OUTDIR - generate the torture tests of the compiler test suite:

  2xx-op-A-B.c       every binary operator on edge values of integer types A and B
                     (cases with undefined behaviour - signed overflow, division by zero,
                     out-of-range shifts - are filtered out using C semantics computed here)
  3xx-layout-N.c     sizeof/offsetof/_Alignof of random structs and unions (bit-fields,
                     nested aggregates, arrays) - must match gcc's layout exactly
  4xx-conv-N.c       conversions between all arithmetic types (and float edge values)
  45x-switch-N.c     switch statements with dense, sparse, negative and huge case values
  47x-staticinit-N.c static initializers holding addresses of objects, members, array
                     elements and functions, string literals, and constant arithmetic
  48x-struct-N.c     random structs passed and returned by value, copied and compared
Expected output comes from gcc (see gen_expected.sh)."""
import os, random, sys

out = sys.argv[1] if len(sys.argv) > 1 else '.'
os.makedirs(out, exist_ok=True)

TYPES = [  # name, bits, signed, printf conversion, cast for printing
    ('_Bool', 1, False), ('char', 8, True), ('signed char', 8, True), ('unsigned char', 8, False),
    ('short', 16, True), ('unsigned short', 16, False), ('int', 32, True), ('unsigned', 32, False),
    ('long', 64, True), ('unsigned long', 64, False), ('long long', 64, True), ('unsigned long long', 64, False),
]
INFO = {t[0]: t for t in TYPES}
RANK = {'_Bool': 0, 'char': 1, 'signed char': 1, 'unsigned char': 1, 'short': 2, 'unsigned short': 2,
        'int': 3, 'unsigned': 3, 'long': 4, 'unsigned long': 4, 'long long': 5, 'unsigned long long': 5}

def promote(t):
    return 'int' if RANK[t] < 3 else t

def common(a, b):
    a, b = promote(a), promote(b)
    if a == b: return a
    sa, sb = INFO[a][2], INFO[b][2]
    if sa == sb: return a if RANK[a] >= RANK[b] else b
    u, s = (a, b) if not sa else (b, a)
    if RANK[u] >= RANK[s]: return u
    if INFO[s][1] > INFO[u][1]: return s
    return {'int': 'unsigned', 'long': 'unsigned long', 'long long': 'unsigned long long'}[s]

def wrap(v, t):
    bits, signed = INFO[t][1], INFO[t][2]
    if t == '_Bool': return 1 if v else 0
    v &= (1 << bits) - 1
    if signed and v >= 1 << (bits - 1): v -= 1 << bits
    return v

def in_range(v, t):
    bits, signed = INFO[t][1], INFO[t][2]
    if signed: return -(1 << (bits - 1)) <= v < (1 << (bits - 1))
    return 0 <= v < (1 << bits)

def edges(t):
    bits, signed = INFO[t][1], INFO[t][2]
    if t == '_Bool': return [0, 1]
    if signed:
        mx = (1 << (bits - 1)) - 1
        return sorted(set([0, 1, -1, 2, -2, 7, mx, -mx - 1, mx - 1, -mx, 100 % (mx + 1), -(100 % (mx + 1))]))
    mx = (1 << bits) - 1
    return sorted(set([0, 1, 2, 3, 7, mx, mx - 1, mx >> 1, (mx >> 1) + 1, 200 % (mx + 1)]))

def c_lit(v, t):
    if t == '_Bool': return '(_Bool)%d' % v
    if v == -(1 << 63): return '(%s)(-9223372036854775807LL - 1)' % t
    if v < 0: return '(%s)%dLL' % (t, v)
    return '(%s)%dULL' % (t, v)

PRINT = {True: ('%lld', 'long long'), False: ('%llu', 'unsigned long long')}

def tdiv(a, b):
    q = abs(a) // abs(b)
    return q if (a >= 0) == (b >= 0) else -q

def op_result(op, a, b, ta, tb):
    """value of a op b in C, or None if undefined"""
    if op in ('<<', '>>'):
        pt = promote(ta)
        a = wrap(a, pt)
        pb = promote(tb)
        b = wrap(b, pb)
        bits = INFO[pt][1]
        if b < 0 or b >= bits: return None
        if op == '<<':
            if INFO[pt][2]:
                if a < 0: return None
                r = a << b
                if not in_range(r, pt): return None
                return r, pt
            return wrap(a << b, pt), pt
        return (a >> b), pt      # >> of a negative value: arithmetic (implementation-defined, gcc)
    ct = common(ta, tb)
    a, b = wrap(a, ct), wrap(b, ct)
    if op in ('<', '<=', '>', '>=', '==', '!='):
        return int(eval('a %s b' % op)), 'int'
    if op in ('&&', '||'):
        return int(bool(a) and bool(b)) if op == '&&' else int(bool(a) or bool(b)), 'int'
    if op in ('&', '|', '^'):
        return wrap(eval('a %s b' % op), ct), ct
    if op in ('/', '%'):
        if b == 0: return None
        q = tdiv(a, b)
        # the quotient must be representable even for % (INT_MIN % -1 traps on x86)
        if INFO[ct][2] and not in_range(q, ct): return None
        r = q if op == '/' else a - q * b
        return wrap(r, ct), ct
    r = {'+': a + b, '-': a - b, '*': a * b}[op]
    if INFO[ct][2]:
        if not in_range(r, ct): return None
        return r, ct
    return wrap(r, ct), ct

OPS = ['+', '-', '*', '/', '%', '<<', '>>', '&', '|', '^', '<', '<=', '>', '>=', '==', '!=', '&&', '||']

def gen_ops():
    """For each pair of integer types: every operator on every pair of edge values, as
    data tables and loops (a table says which cases are defined), plus a sample of the
    same operations written as constant expressions (checks constant folding)."""
    R = random.Random(200)
    names = [t[0] for t in TYPES]
    n = 0
    for ta in names:
        for tb in names:
            n += 1
            ea, eb = edges(ta), edges(tb)
            L = ['/* generated by gen_torture.py: operators on %s and %s. Every result goes into a hash' % (ta, tb),
                 ' * per operator; compile with -DVERBOSE to print each one. */', '#include <stdio.h>',
                 'static unsigned long long h[40];',
                 'static int cnt[40];',
                 'static const char *opname[40];',
                 'static void p(int k, const char *op, int i, int j, long long v) {',
                 '#ifdef VERBOSE',
                 '    printf("%s %d %d = %lld\\n", op, i, j, v);',
                 '#endif',
                 '    opname[k] = op;',
                 '    h[k] = (h[k] ^ (unsigned long long)v ^ ((unsigned long long)(i * 64 + j) << 48)) * 1099511628211ULL;',
                 '    cnt[k]++;',
                 '}',
                 'static void pu(int k, const char *op, int i, int j, unsigned long long v) { p(k, op, i, j, (long long)v); }',
                 'static %s va[%d] = {%s};' % (ta, len(ea), ', '.join(c_lit(v, ta) for v in ea)),
                 'static %s vb[%d] = {%s};' % (tb, len(eb), ', '.join(c_lit(v, tb) for v in eb))]
            body = []
            for k, op in enumerate(OPS):
                defined = [[op_result(op, a, b, ta, tb) is not None for b in eb] for a in ea]
                rt = None
                for a in ea:
                    for b in eb:
                        r = op_result(op, a, b, ta, tb)
                        if r: rt = r[1]
                if rt is None:
                    continue
                L.append('static const unsigned char ok%d[%d][%d] = {%s};' % (k, len(ea), len(eb), ', '.join(
                    '{%s}' % ','.join('1' if d else '0' for d in row) for row in defined)))
                body.append('            if (ok%d[i][j]) %s(%d, "%s", i, j, x %s y);' % (k, 'p' if INFO[rt][2] else 'pu', k, op, op))
            cbody = []
            for k, op in enumerate(['+', '-', '*', '&', '|', '^', '/', '%', '<<', '>>']):
                defined = [[op_result(op, a, b, ta, tb) is not None for b in eb] for a in ea]
                L.append('static const unsigned char cok%d[%d][%d] = {%s};' % (k, len(ea), len(eb), ', '.join(
                    '{%s}' % ','.join('1' if d else '0' for d in row) for row in defined)))
                cbody.append('            if (cok%d[i][j]) { %s x = va[i]; x %s= vb[j]; %s(%d, "%s=", i, j, x); }' % (
                    k, ta, op, 'p' if INFO[ta][2] else 'pu', 20 + k, op))
            L.append('int main(void) {')
            L.append('    for (int i = 0; i < %d; i++)' % len(ea))
            L.append('        for (int j = 0; j < %d; j++) {' % len(eb))
            L.append('            %s x = va[i];' % ta)
            L.append('            %s y = vb[j];' % tb)
            L += body
            L += cbody
            L.append('        }')
            # increments
            for i, a in enumerate(ea[:5]):
                if ta == '_Bool' or not INFO[ta][2] or (in_range(a + 1, ta) and in_range(a - 1, ta)) or RANK[ta] < 3:
                    L.append('    { %s x = va[%d]; %s y = x++; %s z = --x; x--; p(30, "++/--", %d, 0, (long long)x + y + z); }' % (ta, i, ta, ta, i))
            # constant folding: a sample written with literals
            cases = [(a, b, op) for a in ea for b in eb for op in OPS]
            R.shuffle(cases)
            k = 0
            for a, b, op in cases:
                res = op_result(op, a, b, ta, tb)
                if res is None:
                    continue
                k += 1
                if k > 40:
                    break
                v, rt = res
                L.append('    %s(31, "constants", %d, %d, %s %s %s);' % ('p' if INFO[rt][2] else 'pu', ea.index(a), eb.index(b),
                                                                c_lit(a, ta), op, c_lit(b, tb)))
            L.append('    for (int k = 0; k < 40; k++)')
            L.append('        if (cnt[k]) printf("%-9s %4d results, hash %016llx\\n", opname[k], cnt[k], h[k]);')
            L.append('    return 0;')
            L.append('}')
            open(os.path.join(out, 'op-%03d-%s-%s.c' % (n, ta.replace(' ', ''), tb.replace(' ', ''))), 'w').write('\n'.join(L) + '\n')

def gen_layout(count=30):
    R = random.Random(300)
    scal = ['char', 'short', 'int', 'long', 'float', 'double', 'unsigned char', 'long long', 'void *', '_Bool']
    for n in range(count):
        L = ['/* generated by gen_torture.py: struct layout %d */' % n, '#include <stdio.h>', '#include <stddef.h>']
        defs = []
        checks = []
        for k in range(6):
            name = 'T%d' % k
            kind = 'union' if R.random() < 0.2 else 'struct'
            fields = []
            nb = 0
            for f in range(R.randint(1, 7)):
                fname = 'm%d' % f
                r = R.random()
                if r < 0.2 and kind == 'struct':
                    t = R.choice(['int', 'unsigned', 'char', 'unsigned char', 'short', 'unsigned short', 'long', 'unsigned long'])
                    bits = {'char': 8, 'unsigned char': 8, 'short': 16, 'unsigned short': 16, 'int': 32, 'unsigned': 32, 'long': 64, 'unsigned long': 64}[t]
                    w = R.randint(0, bits)
                    if w == 0:
                        fields.append('%s : 0;' % t)
                    else:
                        fields.append('%s %s : %d;' % (t, fname, w))
                        nb += 1
                    continue
                if r < 0.35 and defs:
                    t = R.choice(defs)
                elif r < 0.5:
                    t = R.choice(scal)
                    fname += '[%d]' % R.randint(1, 5)
                else:
                    t = R.choice(scal)
                if r > 0.95:
                    t = R.choice(scal)
                    fields.append('%s %s __attribute__((aligned(%d)));' % (t, fname, R.choice([8, 16])))
                    continue
                fields.append('%s %s;' % (t, fname))
            L.append('%s %s { %s };' % (kind, name, ' '.join(fields)))
            defs.append('%s %s' % (kind, name))
            checks.append('    printf("%s %%zu %%zu\\n", sizeof(%s %s), _Alignof(%s %s));' % (name, kind, name, kind, name))
            for fl in fields:
                nm = fl.split(';')[0].replace('__attribute__((aligned(8)))', '').replace('__attribute__((aligned(16)))', '').split()
                if ':' in fl or not nm: continue
                field = nm[-1].split('[')[0]
                checks.append('    printf("  %s %%zu\\n", offsetof(%s %s, %s));' % (field, kind, name, field))
        L.append('int main(void) {')
        L += checks
        L.append('    return 0;')
        L.append('}')
        open(os.path.join(out, 'layout-%03d.c' % n), 'w').write('\n'.join(L) + '\n')

def gen_conv():
    names = [t[0] for t in TYPES] + ['float', 'double']
    vals_int = [0, 1, -1, 127, 128, 255, 256, -128, -129, 32767, 32768, 65535, 65536, -32769,
                2147483647, 2147483648, 4294967295, 4294967296, -2147483648, -2147483649,
                9223372036854775807, -9223372036854775808, 18446744073709551615, 1234567890123]
    for n, src in enumerate(names):
        L = ['/* generated by gen_torture.py: conversions from %s */' % src, '#include <stdio.h>', 'int main(void) {']
        if src in ('float', 'double'):
            fv = ['0.0', '-0.0', '0.5', '-0.5', '1.0', '-1.0', '1.999', '-1.999', '127.9', '255.5', '-128.5',
                  '32767.5', '65535.75', '2147483647.0', '-2147483648.0', '4294967295.0', '1e10', '-1e10',
                  '9.2233720368547748e18', '1.8446744073709550e19', '3.14159265358979', '1e-30', '1e30']
            for v in fv:
                fval = float(v)
                for dst in names:
                    if dst in ('float', 'double'):
                        L.append('    { volatile %s x = %s; %s y = (%s)x; printf("%s->%s %%.9g\\n", (double)y); }' % (src, v, dst, dst, v, dst))
                        continue
                    if dst == '_Bool':
                        L.append('    { volatile %s x = %s; _Bool y = x; printf("%s->_Bool %%d\\n", y); }' % (src, v, v))
                        continue
                    # in range? (truncation toward zero)
                    t = int(fval)
                    if src == 'float':
                        import struct
                        t = int(struct.unpack('f', struct.pack('f', fval))[0]) if abs(fval) < 3e38 else None
                    if t is None or not in_range(t, dst) or abs(fval) >= 1.8446744073709552e19:
                        continue
                    if src == 'float':
                        import struct
                        fv32 = struct.unpack('f', struct.pack('f', fval))[0]
                        if not in_range(int(fv32), dst): continue
                    sig = INFO[dst][2]
                    L.append('    { volatile %s x = %s; %s y = (%s)x; printf("%s->%s %s\\n", (%s)y); }' % (
                        src, v, dst, dst, v, dst, '%lld' if sig else '%llu', 'long long' if sig else 'unsigned long long'))
        else:
            for v in vals_int:
                if not in_range(v, src) and src != '_Bool':
                    continue
                if src == '_Bool' and v not in (0, 1): continue
                lit = c_lit(v, src) if src != '_Bool' else '(_Bool)%d' % v
                for dst in names:
                    if dst in ('float', 'double'):
                        L.append('    { volatile %s x = %s; %s y = x; printf("%s->%s %%.17g\\n", (double)y); }' % (src, lit, dst, v, dst))
                        continue
                    sig = INFO[dst][2]
                    L.append('    { volatile %s x = %s; %s y = (%s)x; printf("%s->%s %s\\n", (%s)y); }' % (
                        src, lit, dst, dst, v, dst, '%lld' if sig else '%llu', 'long long' if sig else 'unsigned long long'))
        L.append('    return 0;')
        L.append('}')
        open(os.path.join(out, 'conv-%02d-%s.c' % (n, src.replace(' ', ''))), 'w').write('\n'.join(L) + '\n')

def gen_switch(count=12):
    R = random.Random(450)
    for n in range(count):
        t = R.choice(['int', 'unsigned', 'long', 'unsigned char', 'short', 'unsigned long', 'char', 'long long'])
        L = ['/* generated by gen_torture.py: switch on %s */' % t, '#include <stdio.h>']
        nc = R.randint(1, 40)
        style = R.choice(['dense', 'sparse', 'negative', 'huge'])
        cases = set()
        while len(cases) < nc:
            if style == 'dense': v = R.randint(0, 50)
            elif style == 'sparse': v = R.randint(-1000, 100000)
            elif style == 'negative': v = R.randint(-60, 5)
            else: v = R.choice([R.randint(-2**31, 2**31 - 1), R.randint(0, 2**32 - 1), R.randint(-2**63, 2**63 - 1)])
            cases.add(v)
        pt = 'int' if t in ('unsigned char', 'short', 'char') else t
        cases = sorted(set(wrap(c, pt) for c in cases))
        L.append('static int f(%s x) {' % t)
        L.append('    int r = 0;')
        L.append('    switch (x) {')
        for i, c in enumerate(cases):
            if c == -(1 << 63): lit = '(-9223372036854775807LL - 1)'
            else: lit = '%dLL' % c
            if c >= (1 << 63): lit = '%dULL' % c
            L.append('    case %s:' % lit)
            L.append('        r += %d;' % (i + 1))
            if R.random() < 0.7: L.append('        break;')
        if R.random() < 0.7:
            L.append('    default:')
            L.append('        r -= 1;')
        L.append('    }')
        L.append('    return r;')
        L.append('}')
        L.append('int main(void) {')
        probes = set(cases)
        for c in cases: probes |= {c - 1, c + 1}
        for v in sorted(probes)[:200]:
            if -(1 << 63) <= v < (1 << 64):
                lit = '(-9223372036854775807LL - 1)' if v == -(1 << 63) else ('%dULL' % v if v >= (1 << 63) else '%dLL' % v)
                L.append('    printf("%%d\\n", f((%s)%s));' % (t, lit))
        L.append('    return 0;')
        L.append('}')
        open(os.path.join(out, 'switch-%02d.c' % n), 'w').write('\n'.join(L) + '\n')

def gen_staticinit(count=8):
    R = random.Random(470)
    for n in range(count):
        L = ['/* generated by gen_torture.py: static initializers with addresses */', '#include <stdio.h>',
             '#include <stddef.h>', 'struct S { int a; char b[6]; struct { short x, y; } in; double d; long *lp; };',
             'static long L[8] = {1, 2, 3, 4, 5, 6, 7, 8};', 'static int f1(void) { return 11; }', 'int f2(void) { return 22; }',
             'struct S s0 = {1, "hi", {2, 3}, 4.5, &L[2]};']
        inits = []
        for k in range(12):
            r = R.randint(0, 9)
            name = 'v%d' % k
            if r == 0: L.append('long *%s = &L[%d];' % (name, R.randint(0, 7))); inits.append(('*%s' % name, '%ld'))
            elif r == 1: L.append('char *%s = s0.b + %d;' % (name, R.randint(0, 2))); inits.append(('%s' % name, '%s'))
            elif r == 2: L.append('short *%s = &s0.in.%s;' % (name, R.choice('xy'))); inits.append(('*%s' % name, '%d'))
            elif r == 3: L.append('int (*%s)(void) = %s;' % (name, R.choice(['f1', 'f2', '&f1']))); inits.append(('%s()' % name, '%d'))
            elif r == 4: L.append('const char *%s = "literal %d" + %d;' % (name, k, R.randint(0, 4))); inits.append((name, '%s'))
            elif r == 5: L.append('long %s = (long)sizeof(struct S) * %d + offsetof(struct S, d);' % (name, R.randint(1, 9))); inits.append((name, '%ld'))
            elif r == 6: L.append('long **%s = &s0.lp;' % name); inits.append(('**%s' % name, '%ld'))
            elif r == 7: L.append('struct S *%s = &s0;' % name); inits.append(('%s->in.y' % name, '%d'))
            elif r == 8: L.append('long %s[3] = {%d, (%d << 3) | 1, -%d};' % (name, R.randint(0, 99), R.randint(0, 99), R.randint(0, 99))); inits.append(('%s[1] + %s[2]' % (name, name), '%ld'))
            else: L.append('double %s = %d / 3.0 + %d;' % (name, R.randint(1, 99), R.randint(0, 9))); inits.append((name, '%.6f'))
        L.append('struct { void *p; int (*fp)(void); const char *s; } tab[] = {{&L[1], f2, "tab0"}, {&L[5], f1, "tab1"}, {0, 0, 0}};')
        L.append('char *ptrs[] = {s0.b, (char *)&s0.in, (char *)&L[7]};')
        L.append('int main(void) {')
        for e, f in inits:
            L.append('    printf("%s\\n", %s);' % (f, e))
        L.append('    for (int i = 0; tab[i].s; i++) printf("%s %d %d\\n", tab[i].s, tab[i].fp(), (int)((char *)tab[i].p - (char *)&L[0]));')
        L.append('    printf("%d %d\\n", (int)(ptrs[1] - (char *)&s0), (int)(ptrs[2] - (char *)L));')
        L.append('    return 0;')
        L.append('}')
        open(os.path.join(out, 'staticinit-%02d.c' % n), 'w').write('\n'.join(L) + '\n')

def gen_structs(count=10):
    R = random.Random(480)
    scal = ['char', 'short', 'int', 'long', 'float', 'double', 'unsigned char']
    fmt = {'char': '%d', 'short': '%d', 'int': '%d', 'long': '%ld', 'float': '%g', 'double': '%g', 'unsigned char': '%d'}
    for n in range(count):
        L = ['/* generated by gen_torture.py: structs by value */', '#include <stdio.h>', '#include <string.h>']
        types = []
        for k in range(5):
            fl = []
            for f in range(R.randint(1, 6)):
                t = R.choice(scal)
                arr = R.randint(1, 4) if R.random() < 0.3 else 0
                fl.append((t, 'm%d' % f, arr))
            nm = 'R%d' % k
            L.append('typedef struct { %s } %s;' % (' '.join('%s %s%s;' % (t, f, '[%d]' % a if a else '') for t, f, a in fl), nm))
            types.append((nm, fl))
        for nm, fl in types:
            sets, prints, args = [], [], []
            for t, f, a in fl:
                for i in range(max(a, 1)):
                    e = '%s%s' % (f, '[%d]' % i if a else '')
                    sets.append('r.%s = (%s)(seed * %d + %d);' % (e, t, R.randint(1, 9), R.randint(0, 9)))
                    prints.append(e)
                    args.append((t, e))
            L.append('static %s make_%s(int seed) { %s r; memset(&r, 0, sizeof r); %s return r; }' % (nm, nm, nm, ' '.join(sets)))
            L.append('static void show_%s(%s r) { printf("%s%s\\n"%s); }' % (nm, nm, nm, ''.join(' ' + fmt[t] for t, e in args),
                                                                        ''.join(', r.%s' % e for t, e in args)))
            L.append('static %s twice_%s(%s r) { %s return r; }' % (nm, nm, nm, ' '.join(
                'r.%s = (%s)(r.%s * 2);' % (e, t, e) for t, e in args)))
        L.append('static double many(%s) { return 0%s; }' % (
            ', '.join('%s a%d' % (types[i % 5][0], i) for i in range(9)),
            ''.join(' + a%d.%s%s' % (i, types[i % 5][1][0][1], '[0]' if types[i % 5][1][0][2] else '') for i in range(9))))
        L.append('int main(void) {')
        for nm, fl in types:
            L.append('    { %s a = make_%s(%d), b; show_%s(a); b = twice_%s(a); show_%s(b); show_%s(twice_%s(twice_%s(make_%s(3)))); '
                     'b = a; printf("eq %%d\\n", memcmp(&a, &b, sizeof a) == 0); }' % (nm, nm, R.randint(1, 9), nm, nm, nm, nm, nm, nm, nm))
        L.append('    printf("%%g\\n", many(%s));' % ', '.join('make_%s(%d)' % (types[i % 5][0], i) for i in range(9)))
        L.append('    return 0;')
        L.append('}')
        open(os.path.join(out, 'struct-%02d.c' % n), 'w').write('\n'.join(L) + '\n')

gen_ops()
gen_layout()
gen_conv()
gen_switch()
gen_staticinit()
gen_structs()
