/* dump.c - print the intermediate forms for students: cc --dump-tokens, cc --dump-ast.
 * Not needed to compile anything; see docs/compiler.md for a worked example. */
#include "cc.h"
#include <string.h>

static const char *kind_names[] = {"IDENT", "KEYWORD", "PUNCT", "STR", "PPNUM", "NUM", "CHAR", "EOF", "OTHER"};

void dump_tokens(FILE *out, Token *tok) {
    for (Token *t = tok; t && t->kind != TK_EOF; t = t->next) {
        Token *o = t;
        while (o->origin) o = o->origin;
        fprintf(out, "%4d  %-8s %.*s", o->line, kind_names[t->kind], t->len, t->loc);
        if (t->kind == TK_NUM && t->ty) {
            if (is_flonum(t->ty)) fprintf(out, "   (%s %g)", type_name(t->ty), t->fval);
            else fprintf(out, "   (%s %lld)", type_name(t->ty), (long long)t->ival);
        } else if (t->kind == TK_CHAR) {
            fprintf(out, "   (int %lld)", (long long)t->ival);
        } else if (t->kind == TK_STR && t->ty) {
            fprintf(out, "   (%s)", type_name(t->ty));
        }
        if (t->origin) fprintf(out, "   [from macro %.*s]", t->origin->len, t->origin->loc);
        fputc('\n', out);
    }
}

static const char *node_name(NodeKind k) {
    switch (k) {
    case ND_NULL_EXPR: return "null";
    case ND_ADD: return "+";
    case ND_SUB: return "-";
    case ND_MUL: return "*";
    case ND_DIV: return "/";
    case ND_MOD: return "%";
    case ND_BITAND: return "&";
    case ND_BITOR: return "|";
    case ND_BITXOR: return "^";
    case ND_SHL: return "<<";
    case ND_SHR: return ">>";
    case ND_EQ: return "==";
    case ND_NE: return "!=";
    case ND_LT: return "<";
    case ND_LE: return "<=";
    case ND_ASSIGN: return "=";
    case ND_COND: return "?:";
    case ND_COMMA: return ",";
    case ND_MEMBER: return "member";
    case ND_ADDR: return "address-of &";
    case ND_DEREF: return "deref *";
    case ND_NOT: return "!";
    case ND_BITNOT: return "~";
    case ND_LOGAND: return "&&";
    case ND_LOGOR: return "||";
    case ND_NEG: return "negate";
    case ND_RETURN: return "return";
    case ND_IF: return "if";
    case ND_FOR: return "for/while";
    case ND_DO: return "do-while";
    case ND_SWITCH: return "switch";
    case ND_CASE: return "case";
    case ND_BLOCK: return "block";
    case ND_GOTO: return "goto";
    case ND_LABEL: return "label";
    case ND_FUNCALL: return "call";
    case ND_EXPR_STMT: return "expression-statement";
    case ND_STMT_EXPR: return "statement-expression";
    case ND_VAR: return "var";
    case ND_NUM: return "num";
    case ND_CAST: return "cast";
    case ND_MEMZERO: return "zero-fill";
    case ND_VA_START: return "va_start";
    case ND_VA_ARG: return "va_arg";
    case ND_VA_COPY: return "va_copy";
    case ND_BREAK: return "break";
    case ND_CONTINUE: return "continue";
    case ND_BUILTIN: return "builtin";
    default: return "?";
    }
}

static void dump_node(FILE *out, Node *n, int depth, const char *role);

static void dump_list(FILE *out, Node *n, int depth, const char *role) {
    for (; n; n = n->next) dump_node(out, n, depth, role);
}

static void dump_node(FILE *out, Node *n, int depth, const char *role) {
    if (!n) return;
    fprintf(out, "%*s", depth * 2, "");
    if (role) fprintf(out, "%s: ", role);
    fprintf(out, "%s", node_name(n->kind));
    if (n->kind == ND_NUM) {
        if (n->ty && is_flonum(n->ty)) fprintf(out, " %g", n->fval);
        else fprintf(out, " %lld", (long long)n->val);
    }
    if (n->kind == ND_VAR && n->var) {
        if (n->var->is_local) fprintf(out, " %s (local)", *n->var->name ? n->var->name : "<temporary>");
        else fprintf(out, " %s (global)", n->var->asm_name);
    }
    if (n->kind == ND_MEMBER && n->member)
        fprintf(out, " .%.*s (offset %d)", n->member->name ? n->member->name->len : 0,
                n->member->name ? n->member->name->loc : "", n->member->offset);
    if ((n->kind == ND_LABEL || n->kind == ND_GOTO) && n->label) fprintf(out, " %s", n->label);
    if (n->ty && n->kind != ND_BLOCK && n->kind != ND_RETURN && n->kind != ND_IF && n->kind != ND_FOR &&
        n->kind != ND_EXPR_STMT)
        fprintf(out, "   <%s>", type_name(n->ty));
    fputc('\n', out);
    switch (n->kind) {
    case ND_IF:
        dump_node(out, n->cond, depth + 1, "cond");
        dump_node(out, n->then, depth + 1, "then");
        dump_node(out, n->els, depth + 1, "else");
        return;
    case ND_FOR:
        dump_node(out, n->init, depth + 1, "init");
        dump_node(out, n->cond, depth + 1, "cond");
        dump_node(out, n->inc, depth + 1, "step");
        dump_node(out, n->then, depth + 1, "body");
        return;
    case ND_DO:
        dump_node(out, n->then, depth + 1, "body");
        dump_node(out, n->cond, depth + 1, "cond");
        return;
    case ND_SWITCH:
        dump_node(out, n->cond, depth + 1, "value");
        dump_node(out, n->then, depth + 1, "body");
        return;
    case ND_COND:
        dump_node(out, n->cond, depth + 1, "cond");
        dump_node(out, n->then, depth + 1, "then");
        dump_node(out, n->els, depth + 1, "else");
        return;
    case ND_BLOCK:
    case ND_STMT_EXPR:
        dump_list(out, n->body, depth + 1, NULL);
        return;
    case ND_FUNCALL:
        dump_node(out, n->lhs, depth + 1, "function");
        dump_list(out, n->args, depth + 1, "arg");
        return;
    default:
        dump_node(out, n->lhs, depth + 1, NULL);
        dump_node(out, n->rhs, depth + 1, NULL);
    }
}

void dump_ast(FILE *out, Obj *prog) {
    for (Obj *v = prog; v; v = v->next) {
        if (v->is_function) {
            if (!v->is_definition) continue;
            fprintf(out, "function %s   <%s>\n", v->name, type_name(v->ty));
            for (int i = 0; i < v->nparams; i++)
                fprintf(out, "  param %s   <%s>\n", v->params[i]->name, type_name(v->params[i]->ty));
            dump_node(out, v->body, 1, "body");
            continue;
        }
        if (v->is_extern && !v->init_data) continue;
        if (!v->is_definition && !v->is_tentative) continue;
        fprintf(out, "%s %s   <%s>%s\n", v->is_string_lit ? "string" : "variable", v->asm_name, type_name(v->ty),
                v->init_data ? " (initialized)" : "");
    }
}
