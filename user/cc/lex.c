/* lex.c - the tokenizer: source text -> list of preprocessing tokens.
 *
 * Phases 1-3 of C translation: line splices (backslash-newline) are removed first (the
 * removed newlines are re-inserted after the logical line so line numbers stay right),
 * comments become white space, and the text is cut into identifiers, pp-numbers,
 * character constants, string literals and punctuators. Every token remembers its file,
 * line, whether it starts a line (for directives) and whether white space preceded it
 * (for the # operator and -E output). After preprocessing, convert_tokens() turns
 * pp-numbers into typed numbers, decodes literals and marks keywords. */
#include "cc.h"
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include <errno.h>

static SrcFile **files;
static int nfiles, capfiles;

SrcFile **all_srcfiles(int *n) {
    *n = nfiles;
    return files;
}

SrcFile *new_srcfile(const char *name, char *contents) {
    SrcFile *f = aalloc(sizeof *f);
    f->name = astrdup(name);
    f->display = f->name;
    f->contents = contents;
    f->index = nfiles;
    if (nfiles == capfiles) {
        capfiles = capfiles ? capfiles * 2 : 16;
        files = xrealloc(files, sizeof *files * capfiles);
    }
    files[nfiles++] = f;
    return f;
}

int tok_eq(Token *t, const char *s) {
    int n = (int)strlen(s);
    return t->len == n && !memcmp(t->loc, s, n) && t->kind != TK_STR && t->kind != TK_CHAR;
}

char *tok_str(Token *t) { return astrndup(t->loc, t->len); }

Token *copy_token(Token *t) {
    Token *n = aalloc(sizeof *n);
    *n = *t;
    n->next = NULL;
    return n;
}

Token *new_eof(Token *ref) {
    Token *t = copy_token(ref);
    t->kind = TK_EOF;
    t->len = 0;
    return t;
}

static Token *new_token(TokenKind kind, const char *start, const char *end) {
    Token *t = aalloc(sizeof *t);
    t->kind = kind;
    t->loc = start;
    t->len = (int)(end - start);
    return t;
}

/* Remove backslash-newline pairs in place; count them and put the newlines back at the
 * end of the logical line so later lines keep their numbers. Also turns \r\n into \n. */
static void remove_splices(char *p) {
    char *in = p, *out = p;
    int pending = 0;
    while (*in) {
        if (in[0] == '\r' && in[1] == '\n') {
            in++;
            continue;
        }
        if (in[0] == '\\' && in[1] == '\n') {
            in += 2;
            pending++;
        } else if (in[0] == '\\' && in[1] == '\r' && in[2] == '\n') {
            in += 3;
            pending++;
        } else if (*in == '\n') {
            *out++ = *in++;
            for (; pending > 0; pending--) *out++ = '\n';
        } else {
            *out++ = *in++;
        }
    }
    for (; pending > 0; pending--) *out++ = '\n';
    *out = 0;
}

int lex_asm_mode;
static int ident_start(int c) { return isalpha(c) || c == '_' || (c == '$' && !lex_asm_mode) || c >= 0x80; }
static int ident_char(int c) { return isalnum(c) || c == '_' || (c == '$' && !lex_asm_mode) || c >= 0x80; }

static const char *puncts[] = {
    "<<=", ">>=", "...", "==", "!=", "<=", ">=", "->", "++", "--", "<<", ">>", "+=", "-=",
    "*=", "/=", "%=", "&=", "|=", "^=", "&&", "||", "##",
};

static int punct_len(const char *p) {
    for (size_t i = 0; i < sizeof puncts / sizeof *puncts; i++) {
        int n = (int)strlen(puncts[i]);
        if (!strncmp(p, puncts[i], n)) return n;
    }
    return ispunct((unsigned char)*p) ? 1 : 0;
}

/* End of a quoted literal starting at the opening quote p; NULL if unterminated. */
static const char *literal_end(const char *p, char q) {
    for (p++; *p != q; p++) {
        if (*p == '\n' || *p == 0) return NULL;
        if (*p == '\\' && p[1]) p++;
    }
    return p + 1;
}

Token *tokenize_string(SrcFile *f, char *text) {
    remove_splices(text);
    Token head = {0};
    Token *cur = &head;
    const char *p = text;
    int line = 1, bol = 1, space = 0;
    while (*p) {
        if (*p == '\n') {
            p++;
            line++;
            bol = 1;
            space = 0;
            continue;
        }
        if (*p == ' ' || *p == '\t' || *p == '\f' || *p == '\v' || *p == '\r') {
            p++;
            space = 1;
            continue;
        }
        if (p[0] == '/' && p[1] == '/') {
            while (*p && *p != '\n') p++;
            space = 1;
            continue;
        }
        if (p[0] == '/' && p[1] == '*') {
            const char *s = p;
            int sline = line;
            p += 2;
            while (*p && !(p[0] == '*' && p[1] == '/')) {
                if (*p == '\n') line++;
                p++;
            }
            if (!*p) {
                error_at(f, sline, s, "unterminated comment");
                break;
            }
            p += 2;
            space = 1;
            continue;
        }
        Token *t = NULL;
        const char *start = p;
        /* string and character literals, with optional prefixes */
        int plen = 0;
        if (p[0] == 'u' && p[1] == '8' && p[2] == '"') plen = 2;
        else if ((p[0] == 'L' || p[0] == 'u' || p[0] == 'U') && (p[1] == '"' || p[1] == '\'')) plen = 1;
        if (*p == '"' || *p == '\'' || plen) {
            char q = p[plen];
            const char *e = literal_end(p + plen, q);
            int bad = 0;
            if (!e) {
                bad = 1;
                e = p + plen + 1;
                while (*e && *e != '\n') e++;
            }
            t = new_token(q == '"' ? TK_STR : TK_CHAR, start, e);
            t->bad = (unsigned char)bad;
            p = e;
        } else if (isdigit((unsigned char)*p) || (*p == '.' && isdigit((unsigned char)p[1]))) {
            p++;
            for (;;) {
                if (p[0] && p[1] && strchr("eEpP", p[0]) && strchr("+-", p[1])) p += 2;
                else if (isalnum((unsigned char)*p) || *p == '.' || *p == '_') p++;
                else break;
            }
            t = new_token(TK_PPNUM, start, p);
        } else if (ident_start((unsigned char)*p)) {
            while (ident_char((unsigned char)*p)) p++;
            t = new_token(TK_IDENT, start, p);
        } else {
            int n = punct_len(p);
            if (n) {
                t = new_token(TK_PUNCT, start, p + n);
                p += n;
            } else {
                t = new_token(TK_OTHER, start, p + 1);
                p++;
            }
        }
        t->file = f;
        t->line = line;
        t->bol = (unsigned char)bol;
        t->space = (unsigned char)space;
        bol = space = 0;
        cur = cur->next = t;
    }
    Token *eof = new_token(TK_EOF, p, p);
    eof->file = f;
    eof->line = line;
    eof->bol = 1;
    cur->next = eof;
    return head.next;
}

Token *tokenize_file(const char *path, SrcFile **out) {
    size_t len;
    char *text = read_file(path, &len);
    if (!text) return NULL;
    /* copy into the arena so it lives exactly as long as the tokens */
    char *a = aalloc(len + 2);
    memcpy(a, text, len + 1);
    free(text);
    /* a UTF-8 byte order mark is ignored */
    if ((unsigned char)a[0] == 0xef && (unsigned char)a[1] == 0xbb && (unsigned char)a[2] == 0xbf)
        a += 3;
    SrcFile *f = new_srcfile(path, a);
    if (out) *out = f;
    return tokenize_string(f, a);
}

/* ---- keywords ------------------------------------------------------------------------ */
static const char *keywords[] = {
    "return", "if", "else", "for", "while", "do", "switch", "case", "default", "break",
    "continue", "goto", "sizeof", "struct", "union", "enum", "typedef", "static", "extern",
    "auto", "register", "const", "volatile", "restrict", "inline", "void", "_Bool", "char",
    "short", "int", "long", "signed", "unsigned", "float", "double", "_Alignof", "_Alignas",
    "_Static_assert", "_Noreturn", "_Thread_local", "_Atomic", "_Complex", "_Imaginary",
    "_Generic", "__attribute__", "__attribute", "__restrict", "__restrict__", "__inline",
    "__inline__", "__const", "__volatile", "__volatile__", "__signed", "__signed__",
    "__extension__", "__alignof__", "__alignof", "typeof", "__typeof__", "__typeof", "asm",
    "__asm__", "__asm", "__builtin_va_list", "__builtin_va_start", "__builtin_va_arg",
    "__builtin_va_end", "__builtin_va_copy", "__builtin_offsetof", "__int128", "_Float128",
    "__label__",
};
static HashMap kwmap;

int is_keyword(Token *t) {
    if (!kwmap.cap)
        for (size_t i = 0; i < sizeof keywords / sizeof *keywords; i++)
            hm_put(&kwmap, keywords[i], (int)strlen(keywords[i]), (void *)1);
    return hm_get(&kwmap, t->loc, t->len) != NULL;
}

/* ---- literals ------------------------------------------------------------------------ */
static int hexval(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return c - 'A' + 10;
}

/* Decode one (possibly escaped) character at *pp; returns its value. */
static uint32_t read_escaped(Token *t, const char **pp, int *is_ucn) {
    const char *p = *pp;
    *is_ucn = 0;
    if (*p != '\\') {
        /* a UTF-8 sequence counts as one code point for wide literals */
        *pp = p + 1;
        return (unsigned char)*p;
    }
    p++;
    uint32_t c;
    if (*p >= '0' && *p <= '7') {
        c = 0;
        for (int i = 0; i < 3 && *p >= '0' && *p <= '7'; i++) c = c * 8 + (*p++ - '0');
        *pp = p;
        return c;
    }
    if (*p == 'x') {
        p++;
        if (!isxdigit((unsigned char)*p)) error_tok(t, "\\x used with no following hex digits");
        c = 0;
        while (isxdigit((unsigned char)*p)) c = c * 16 + hexval(*p++);
        *pp = p;
        return c;
    }
    if (*p == 'u' || *p == 'U') {
        int n = *p == 'u' ? 4 : 8;
        p++;
        c = 0;
        for (int i = 0; i < n; i++) {
            if (!isxdigit((unsigned char)*p)) {
                error_tok(t, "incomplete universal character name");
                break;
            }
            c = c * 16 + hexval(*p++);
        }
        *pp = p;
        *is_ucn = 1;
        return c;
    }
    *pp = p + 1;
    switch (*p) {
    case 'a': return 7;
    case 'b': return 8;
    case 't': return 9;
    case 'n': return 10;
    case 'v': return 11;
    case 'f': return 12;
    case 'r': return 13;
    case 'e': case 'E': return 27;
    case '\\': case '\'': case '"': case '?': return (unsigned char)*p;
    default:
        warn_tok(t, "unknown escape sequence '\\%c'", *p);
        return (unsigned char)*p;
    }
}

static int encode_utf8(char *buf, uint32_t c) {
    if (c < 0x80) { buf[0] = (char)c; return 1; }
    if (c < 0x800) { buf[0] = (char)(0xc0 | (c >> 6)); buf[1] = (char)(0x80 | (c & 0x3f)); return 2; }
    if (c < 0x10000) {
        buf[0] = (char)(0xe0 | (c >> 12)); buf[1] = (char)(0x80 | ((c >> 6) & 0x3f));
        buf[2] = (char)(0x80 | (c & 0x3f));
        return 3;
    }
    buf[0] = (char)(0xf0 | (c >> 18)); buf[1] = (char)(0x80 | ((c >> 12) & 0x3f));
    buf[2] = (char)(0x80 | ((c >> 6) & 0x3f)); buf[3] = (char)(0x80 | (c & 0x3f));
    return 4;
}

/* Decode a UTF-8 sequence (for wide literals); invalid bytes are taken as they are. */
static uint32_t decode_utf8(const char **pp) {
    const unsigned char *p = (const unsigned char *)*pp;
    uint32_t c = p[0];
    int n = 0;
    if (c >= 0xf0 && c < 0xf8) { c &= 7; n = 3; }
    else if (c >= 0xe0) { c &= 15; n = 2; }
    else if (c >= 0xc0) { c &= 31; n = 1; }
    else { *pp += 1; return c; }
    for (int i = 1; i <= n; i++) {
        if ((p[i] & 0xc0) != 0x80) { *pp += 1; return p[0]; }
        c = (c << 6) | (p[i] & 0x3f);
    }
    *pp += n + 1;
    return c;
}

/* element type of a literal with this prefix */
static Type *prefix_elem(const char *p, int *plen) {
    if (p[0] == 'u' && p[1] == '8') { *plen = 2; return ty_char; }
    if (p[0] == 'L') { *plen = 1; return ty_int; }
    if (p[0] == 'u') { *plen = 1; return ty_ushort; }
    if (p[0] == 'U') { *plen = 1; return ty_uint; }
    *plen = 0;
    return ty_char;
}

static void convert_string(Token *t) {
    int plen;
    Type *elem = prefix_elem(t->loc, &plen);
    const char *p = t->loc + plen + 1, *end = t->loc + t->len - 1;
    int esz = elem->size;
    char *buf = aalloc((size_t)(t->len + 1) * 4 + 8);
    int n = 0;      /* elements */
    while (p < end) {
        uint32_t c;
        int ucn = 0;
        if (*p == '\\') c = read_escaped(t, &p, &ucn);
        else if (esz > 1) c = decode_utf8(&p);
        else c = (unsigned char)*p++;
        if (esz == 1) {
            if (ucn) n += encode_utf8(buf + n, c);
            else buf[n++] = (char)c;
        } else if (esz == 2) {
            if (c >= 0x10000) {
                c -= 0x10000;
                uint16_t hi = (uint16_t)(0xd800 + (c >> 10)), lo = (uint16_t)(0xdc00 + (c & 0x3ff));
                memcpy(buf + n * 2, &hi, 2); n++;
                memcpy(buf + n * 2, &lo, 2); n++;
            } else {
                uint16_t v = (uint16_t)c;
                memcpy(buf + n * 2, &v, 2);
                n++;
            }
        } else {
            memcpy(buf + n * 4, &c, 4);
            n++;
        }
    }
    n++;    /* terminator, already zero */
    t->str = buf;
    t->strsize = n * esz;
    t->ty = array_of(elem, n);
}

static void convert_char(Token *t) {
    int plen;
    Type *elem = prefix_elem(t->loc, &plen);
    const char *p = t->loc + plen + 1, *end = t->loc + t->len - 1;
    if (p >= end) {
        error_tok(t, "empty character constant");
        t->ty = ty_int;
        return;
    }
    int64_t v = 0;
    int nchars = 0;
    while (p < end) {
        int ucn;
        uint32_t c;
        if (*p == '\\') c = read_escaped(t, &p, &ucn);
        else if (plen) c = decode_utf8(&p);
        else c = (unsigned char)*p++;
        if (!plen) {
            if (ucn && c >= 0x80) {
                char b[4];
                int k = encode_utf8(b, c);
                for (int i = 0; i < k; i++) v = (v << 8) | (unsigned char)b[i];
                nchars += k;
                continue;
            }
            /* plain char is signed: a single character constant has the value of
             * (char)c; multi-character constants combine bytes like gcc */
            v = (v << 8) | (c & 0xff);
        } else {
            v = c;
        }
        nchars++;
    }
    if (!plen) {
        if (nchars == 1) v = (signed char)v;
        else {
            if (nchars > 4) warn_tok(t, "character constant too long for its type");
            else warn_tok(t, "multi-character character constant");
            v = (int32_t)(uint32_t)v;
        }
        t->ty = ty_int;
    } else {
        t->ty = elem == ty_int ? ty_int : elem;
        if (elem == ty_ushort) v = (uint16_t)v;
        if (elem == ty_uint) v = (uint32_t)v;
    }
    t->ival = v;
}

/* Integer constant: value and type by C11 6.4.4.1 (decimal: int, long; octal/hex/binary
 * also allow the unsigned variants). */
static int convert_int(Token *t) {
    const char *p = t->loc, *end = t->loc + t->len;
    int base = 10;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X') && isxdigit((unsigned char)p[2])) { base = 16; p += 2; }
    else if (p[0] == '0' && (p[1] == 'b' || p[1] == 'B') && (p[2] == '0' || p[2] == '1')) { base = 2; p += 2; }
    else if (p[0] == '0') base = 8;
    uint64_t v = 0;
    int overflow = 0;
    const char *d = p;
    for (; p < end; p++) {
        int c = (unsigned char)*p, dv;
        if (isdigit(c)) dv = c - '0';
        else if (base == 16 && isxdigit(c)) dv = hexval(c);
        else break;
        if (dv >= base) return 0;
        if (v > (UINT64_MAX - dv) / base) overflow = 1;
        v = v * base + dv;
    }
    if (p == d && base != 8) return 0;
    int l = 0, u = 0;
    for (; p < end; p++) {
        if ((*p == 'u' || *p == 'U') && !u) u = 1;
        else if ((p[0] == 'l' && p[1] == 'l') || (p[0] == 'L' && p[1] == 'L')) { if (l) return 0; l = 2; p++; }
        else if ((*p == 'l' || *p == 'L') && !l) l = 1;
        else return 0;
    }
    if (overflow) warn_tok(t, "integer constant is too large for its type");
    Type *ty;
    if (base == 10) {
        if (u) ty = l == 2 ? ty_ullong : (l == 1 || v > UINT32_MAX) ? ty_ulong : ty_uint;
        else if (l == 2) ty = ty_llong;
        else if (l == 1) ty = ty_long;
        else ty = v <= INT32_MAX ? ty_int : ty_long;
        if (!u && v > INT64_MAX) {
            warn_tok(t, "integer constant is so large that it is unsigned");
            ty = l == 2 ? ty_ullong : ty_ulong;
        }
    } else {
        if (u) ty = l == 2 ? ty_ullong : (l == 1 || v > UINT32_MAX) ? ty_ulong : ty_uint;
        else if (l == 2) ty = v > INT64_MAX ? ty_ullong : ty_llong;
        else if (l == 1) ty = v > INT64_MAX ? ty_ulong : ty_long;
        else if (v <= INT32_MAX) ty = ty_int;
        else if (v <= UINT32_MAX) ty = ty_uint;
        else if (v <= INT64_MAX) ty = ty_long;
        else ty = ty_ulong;
    }
    t->kind = TK_NUM;
    t->ty = ty;
    t->ival = (int64_t)v;
    return 1;
}

static void convert_number(Token *t) {
    if (convert_int(t)) return;
    /* floating constant */
    char *s = tok_str(t);
    char *end;
    double d;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        /* hexadecimal floating constant: 0xH.HHHp[+-]D */
        const char *p = s + 2;
        double m = 0;
        int exp = 0, any = 0;
        while (isxdigit((unsigned char)*p)) { m = m * 16 + hexval(*p++); any = 1; }
        if (*p == '.') {
            p++;
            while (isxdigit((unsigned char)*p)) { m = m * 16 + hexval(*p++); exp -= 4; any = 1; }
        }
        if (!any || (*p != 'p' && *p != 'P')) {
            error_tok(t, "invalid numeric constant '%s'", s);
            t->kind = TK_NUM;
            t->ty = ty_int;
            return;
        }
        p++;
        int sign = 1, e = 0;
        if (*p == '+') p++;
        else if (*p == '-') { sign = -1; p++; }
        while (isdigit((unsigned char)*p)) e = e * 10 + (*p++ - '0');
        d = ldexp(m, exp + sign * e);
        end = (char *)p;
    } else {
        errno = 0;
        d = strtod(s, &end);
        if (end == s) {
            error_tok(t, "invalid numeric constant '%s'", s);
            t->kind = TK_NUM;
            t->ty = ty_int;
            return;
        }
    }
    Type *ty = ty_double;
    if (*end == 'f' || *end == 'F') { ty = ty_float; end++; }
    else if (*end == 'l' || *end == 'L') { ty = ty_ldouble; end++; }
    if (*end) error_tok(t, "invalid suffix '%s' on numeric constant", end);
    t->kind = TK_NUM;
    t->fval = ty == ty_float ? (float)d : d;
    t->ty = ty;
}

void convert_tokens(Token *tok) {
    for (Token *t = tok; t; t = t->next) {
        if (t->bad) {
            error_tok(t, "missing terminating %c character", t->kind == TK_STR ? '"' : '\'');
            t->kind = TK_NUM;
            t->ty = ty_int;
            t->ival = 0;
            continue;
        }
        if (t->kind == TK_IDENT && is_keyword(t)) t->kind = TK_KEYWORD;
        else if (t->kind == TK_PPNUM) convert_number(t);
        else if (t->kind == TK_STR) convert_string(t);
        else if (t->kind == TK_CHAR) convert_char(t);
    }
}
