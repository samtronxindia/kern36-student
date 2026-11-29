/* arith.c - $((expression)): signed 64-bit integer arithmetic, C operator precedence.
 *
 *   ,  = += -= *= /= %= <<= >>= &= ^= |=  ?:  ||  &&  |  ^  &  == !=  < <= > >=
 *   << >>  + -  * / %  unary + - ! ~  ++ -- (prefix and postfix)  ( )
 * Numbers: decimal, 0x hexadecimal, 0 octal. A name is a variable; an unset or empty
 * variable is 0, and a variable's value is itself evaluated as an expression.
 * Each precedence level is one function (recursive descent), from lowest (comma) to
 * highest (primary). */
#include "sh.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

struct arith {
    const char *s;
    int err;
    int noeval;  /* inside the untaken branch of && || ?: : parse but do not assign */
    int depth;
};

static long expr_comma(struct arith *a);
static long expr_assign(struct arith *a);

static void skip_ws(struct arith *a) { while (isspace((unsigned char)*a->s)) a->s++; }

static void error(struct arith *a, const char *msg) {
    if (!a->err) fprintf(stderr, "sh: arithmetic: %s\n", msg);
    a->err = 1;
}

/* Match operator op, unless the text actually holds a longer operator that starts with
 * it ("<" must not match the start of "<<" or "<=", "&" not the start of "&&" ...). */
static int match(struct arith *a, const char *op) {
    static const char *const ops[] = { "<<=", ">>=", "<<", ">>", "<=", ">=", "==", "!=", "&&", "||",
                                       "+=", "-=", "*=", "/=", "%=", "&=", "^=", "|=", "++", "--", 0 };
    skip_ws(a);
    size_t n = strlen(op);
    if (strncmp(a->s, op, n)) return 0;
    for (int i = 0; ops[i]; i++) {
        size_t l = strlen(ops[i]);
        if (l > n && !strncmp(ops[i], op, n) && !strncmp(a->s, ops[i], l)) return 0;
    }
    a->s += n;
    return 1;
}

static long var_value(struct arith *a, const char *name) {
    const char *v = var_get(name);
    if (!v || !*v) {
        if (!v && sh.nounset) { fprintf(stderr, "sh: %s: unbound variable\n", name); a->err = 1; }
        return 0;
    }
    if (a->depth > 32) { error(a, "variable references nested too deeply"); return 0; }
    struct arith sub = { v, 0, 0, a->depth + 1 };
    long r = expr_comma(&sub);
    skip_ws(&sub);
    if (sub.err || *sub.s) { if (!sub.err) fprintf(stderr, "sh: arithmetic: %s: bad number\n", v); a->err = 1; }
    return r;
}

static void assign(struct arith *a, const char *name, long v) {
    if (a->noeval || a->err) return;
    var_set_int(name, v);
}

static long primary(struct arith *a) {
    skip_ws(a);
    if (*a->s == '(') {
        a->s++;
        long v = expr_comma(a);
        if (!match(a, ")")) error(a, "missing )");
        return v;
    }
    if (isdigit((unsigned char)*a->s)) {
        char *end;
        long v = strtol(a->s, &end, 0);
        if (isalnum((unsigned char)*end) || *end == '_') { error(a, "bad number"); return 0; }
        a->s = end;
        return v;
    }
    if (isalpha((unsigned char)*a->s) || *a->s == '_') {
        const char *st = a->s;
        while (isalnum((unsigned char)*a->s) || *a->s == '_') a->s++;
        char name[256];
        size_t n = (size_t)(a->s - st);
        if (n >= sizeof name) { error(a, "name too long"); return 0; }
        memcpy(name, st, n);
        name[n] = 0;
        skip_ws(a);
        /* postfix ++ / -- */
        if (a->s[0] == '+' && a->s[1] == '+') { a->s += 2; long v = var_value(a, name); assign(a, name, v + 1); return v; }
        if (a->s[0] == '-' && a->s[1] == '-') { a->s += 2; long v = var_value(a, name); assign(a, name, v - 1); return v; }
        return var_value(a, name);
    }
    if (*a->s) error(a, "syntax error");
    else error(a, "expression expected");
    return 0;
}

static long unary(struct arith *a) {
    skip_ws(a);
    if ((a->s[0] == '+' || a->s[0] == '-') && a->s[1] == a->s[0]) {
        int inc = a->s[0] == '+';
        a->s += 2;
        skip_ws(a);
        const char *st = a->s;
        while (isalnum((unsigned char)*a->s) || *a->s == '_') a->s++;
        char name[256];
        size_t n = (size_t)(a->s - st);
        if (!n || n >= sizeof name || isdigit((unsigned char)*st)) { error(a, "++/-- needs a variable"); return 0; }
        memcpy(name, st, n);
        name[n] = 0;
        long v = var_value(a, name) + (inc ? 1 : -1);
        assign(a, name, v);
        return v;
    }
    if (*a->s == '+') { a->s++; return unary(a); }
    if (*a->s == '-') { a->s++; return -unary(a); }
    if (*a->s == '!') { a->s++; return !unary(a); }
    if (*a->s == '~') { a->s++; return ~unary(a); }
    return primary(a);
}

static long mul(struct arith *a) {
    long v = unary(a);
    for (;;) {
        if (match(a, "*")) v *= unary(a);
        else if (match(a, "/") || match(a, "%")) {
            char op = a->s[-1];
            long r = unary(a);
            if (r == 0) { if (!a->noeval) error(a, "division by zero"); v = 0; continue; }
            if (r == -1) v = op == '/' ? -v : 0;   /* avoids LONG_MIN / -1 overflow trap */
            else v = op == '/' ? v / r : v % r;
        } else return v;
    }
}

static long add(struct arith *a) {
    long v = mul(a);
    for (;;) {
        if (match(a, "+")) v = (long)((unsigned long)v + (unsigned long)mul(a));
        else if (match(a, "-")) v = (long)((unsigned long)v - (unsigned long)mul(a));
        else return v;
    }
}

static long shift(struct arith *a) {
    long v = add(a);
    for (;;) {
        if (match(a, "<<")) v = (long)((unsigned long)v << (add(a) & 63));
        else if (match(a, ">>")) v >>= (add(a) & 63);
        else return v;
    }
}

static long rel(struct arith *a) {
    long v = shift(a);
    for (;;) {
        if (match(a, "<=")) v = v <= shift(a);
        else if (match(a, ">=")) v = v >= shift(a);
        else if (match(a, "<")) v = v < shift(a);
        else if (match(a, ">")) v = v > shift(a);
        else return v;
    }
}

static long eq(struct arith *a) {
    long v = rel(a);
    for (;;) {
        if (match(a, "==")) v = v == rel(a);
        else if (match(a, "!=")) v = v != rel(a);
        else return v;
    }
}

static long band(struct arith *a) { long v = eq(a); while (match(a, "&")) v &= eq(a); return v; }
static long bxor(struct arith *a) { long v = band(a); while (match(a, "^")) v ^= band(a); return v; }
static long bor(struct arith *a) { long v = bxor(a); while (match(a, "|")) v |= bxor(a); return v; }

static long land(struct arith *a) {
    long v = bor(a);
    while (match(a, "&&")) {
        int skip = !v;
        a->noeval += skip;
        long r = bor(a);
        a->noeval -= skip;
        v = v && r;
    }
    return v;
}

static long lor(struct arith *a) {
    long v = land(a);
    while (match(a, "||")) {
        int skip = v != 0;
        a->noeval += skip;
        long r = land(a);
        a->noeval -= skip;
        v = v || r;
    }
    return v;
}

static long cond(struct arith *a) {
    long c = lor(a);
    if (!match(a, "?")) return c;
    a->noeval += !c;
    long x = expr_assign(a);
    a->noeval -= !c;
    if (!match(a, ":")) { error(a, "missing : in ?:"); return 0; }
    a->noeval += !!c;
    long y = cond(a);
    a->noeval -= !!c;
    return c ? x : y;
}

static long expr_assign(struct arith *a) {
    skip_ws(a);
    const char *save = a->s;
    if (isalpha((unsigned char)*a->s) || *a->s == '_') {
        const char *st = a->s;
        while (isalnum((unsigned char)*a->s) || *a->s == '_') a->s++;
        char name[256];
        size_t n = (size_t)(a->s - st);
        if (n < sizeof name) {
            memcpy(name, st, n);
            name[n] = 0;
            skip_ws(a);
            static const char *const ops[] = { "<<=", ">>=", "+=", "-=", "*=", "/=", "%=", "&=", "^=", "|=", "=", 0 };
            for (int i = 0; ops[i]; i++) {
                size_t ol = strlen(ops[i]);
                if (strncmp(a->s, ops[i], ol) || (ol == 1 && a->s[1] == '=')) continue;
                a->s += ol;
                long r = expr_assign(a);
                long v = ol == 1 ? r : var_value(a, name);
                switch (ops[i][0]) {
                case '+': v += r; break;
                case '-': v -= r; break;
                case '*': v *= r; break;
                case '/': case '%':
                    if (r == 0) { if (!a->noeval) error(a, "division by zero"); return 0; }
                    v = ops[i][0] == '/' ? (r == -1 ? -v : v / r) : (r == -1 ? 0 : v % r);
                    break;
                case '&': v &= r; break;
                case '^': v ^= r; break;
                case '|': v |= r; break;
                case '<': v = (long)((unsigned long)v << (r & 63)); break;
                case '>': v >>= (r & 63); break;
                }
                assign(a, name, v);
                return v;
            }
        }
        a->s = save;
    }
    return cond(a);
}

static long expr_comma(struct arith *a) {
    long v = expr_assign(a);
    while (match(a, ",")) v = expr_assign(a);
    return v;
}

long arith_eval(const char *expr, int *err) {
    struct arith a = { expr, 0, 0, 0 };
    skip_ws(&a);
    if (!*a.s) { *err = 0; return 0; }   /* $(( )) is 0 */
    long v = expr_comma(&a);
    skip_ws(&a);
    if (!a.err && *a.s) {
        fprintf(stderr, "sh: arithmetic: syntax error near \"%s\"\n", a.s);
        a.err = 1;
    }
    *err = a.err;
    return v;
}
