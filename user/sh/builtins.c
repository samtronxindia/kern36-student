/* builtins.c - commands that run inside the shell process.
 * Some must (cd, exit, export, set, read: they change the shell itself); others are
 * builtins for speed (echo, test, printf, true, false). Each is a function
 * int bi_NAME(int argc, char **argv) returning the exit status; the table at the end
 * maps names to functions and holds the one-line help shown by "help". */
#include "sh.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>

static int usage(const char *name, const char *u) {
    fprintf(stderr, "sh: %s: usage: %s %s\n", name, name, u);
    return 2;
}

static int parse_int(const char *s, long *out) {
    char *end;
    errno = 0;
    long v = strtol(s, &end, 10);
    if (!*s || *end || errno) return -1;
    *out = v;
    return 0;
}

/* ---- trivial ones ---------------------------------------------------------------------- */
static int bi_true(int argc, char **argv) { (void)argc; (void)argv; return 0; }
static int bi_false(int argc, char **argv) { (void)argc; (void)argv; return 1; }

/* ---- echo and printf ------------------------------------------------------------------- */
/* Interpret one backslash escape at *s (s points after the backslash). Appends the
 * character to out (or sets *stop for \c). Returns the number of characters used. */
static int escape(const char *s, struct strbuf *out, int *stop, int octal_needs_zero) {
    switch (*s) {
    case 'n': sb_putc(out, '\n'); return 1;
    case 't': sb_putc(out, '\t'); return 1;
    case 'r': sb_putc(out, '\r'); return 1;
    case 'a': sb_putc(out, '\a'); return 1;
    case 'b': sb_putc(out, '\b'); return 1;
    case 'f': sb_putc(out, '\f'); return 1;
    case 'v': sb_putc(out, '\v'); return 1;
    case 'e': case 'E': sb_putc(out, 27); return 1;
    case '\\': sb_putc(out, '\\'); return 1;
    case 'c': *stop = 1; return 1;
    case 'x': {
        int v = 0, n = 0;
        while (n < 2 && isxdigit((unsigned char)s[1 + n])) {
            char c = s[1 + n];
            v = v * 16 + (isdigit((unsigned char)c) ? c - '0' : tolower((unsigned char)c) - 'a' + 10);
            n++;
        }
        if (!n) { sb_putc(out, '\\'); sb_putc(out, 'x'); return 1; }
        sb_putc(out, (char)v);
        return 1 + n;
    }
    case '0': case '1': case '2': case '3': case '4': case '5': case '6': case '7': {
        int start = 0;
        if (octal_needs_zero) {      /* echo -e and %b: \0NNN */
            if (*s != '0') { sb_putc(out, '\\'); return 0; }
            start = 1;
        }
        int v = 0, n = 0;
        while (n < 3 && s[start + n] >= '0' && s[start + n] <= '7') { v = v * 8 + (s[start + n] - '0'); n++; }
        sb_putc(out, (char)v);
        return start + n;
    }
    default:
        sb_putc(out, '\\');
        return 0;
    }
}

int bi_echo(int argc, char **argv) {
    int nl = 1, esc = 0, i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        const char *o = argv[i] + 1;
        if (strspn(o, "neE") != strlen(o)) break;    /* not an option: print it */
        for (; *o; o++) {
            if (*o == 'n') nl = 0;
            else if (*o == 'e') esc = 1;
            else esc = 0;
        }
    }
    struct strbuf out = { 0, 0, 0 };
    sb_puts(&out, "");
    int stop = 0;
    for (int first = i; i < argc && !stop; i++) {
        if (i > first) sb_putc(&out, ' ');
        for (const char *s = argv[i]; *s && !stop; s++) {
            if (esc && *s == '\\' && s[1]) s += escape(s + 1, &out, &stop, 1);
            else sb_putc(&out, *s);
        }
    }
    if (nl && !stop) sb_putc(&out, '\n');
    fwrite(out.s, 1, out.len, stdout);
    free(out.s);
    fflush(stdout);
    if (ferror(stdout)) { clearerr(stdout); return 1; }
    return 0;
}

/* printf FORMAT [ARG...]: the format is reused while arguments remain. */
static long long num_arg(const char *s, int *bad) {
    if (s[0] == '\'' || s[0] == '"') return (unsigned char)s[1];  /* 'c -> character code */
    char *end;
    errno = 0;
    long long v = strtoll(s, &end, 0);
    if (*s && (*end || errno)) {
        /* allow large unsigned values */
        errno = 0;
        unsigned long long u = strtoull(s, &end, 0);
        if (*end || errno) { fprintf(stderr, "sh: printf: %s: invalid number\n", s); *bad = 1; return v; }
        return (long long)u;
    }
    return v;
}

static int bi_printf(int argc, char **argv) {
    if (argc < 2) return usage("printf", "FORMAT [ARGUMENT...]");
    const char *fmt = argv[1];
    int ai = 2, bad = 0, stop = 0;
    struct strbuf out = { 0, 0, 0 };
    sb_puts(&out, "");
    do {
        int used_arg = 0;
        for (const char *s = fmt; *s && !stop; s++) {
            if (*s == '\\') { s += escape(s + 1, &out, &stop, 0); continue; }
            if (*s != '%') { sb_putc(&out, *s); continue; }
            if (s[1] == '%') { sb_putc(&out, '%'); s++; continue; }
            /* collect the conversion specification */
            char spec[64];
            int k = 0;
            spec[k++] = '%';
            s++;
            while (*s && strchr("-+ #0", *s) && k < 40) spec[k++] = *s++;
            if (*s == '*') {
                int w = ai < argc ? (int)num_arg(argv[ai++], &bad) : 0;
                used_arg = 1;
                k += snprintf(spec + k, sizeof spec - (size_t)k, "%d", w);
                s++;
            } else while (isdigit((unsigned char)*s) && k < 50) spec[k++] = *s++;
            if (*s == '.') {
                spec[k++] = *s++;
                if (*s == '*') {
                    int p = ai < argc ? (int)num_arg(argv[ai++], &bad) : 0;
                    used_arg = 1;
                    k += snprintf(spec + k, sizeof spec - (size_t)k, "%d", p);
                    s++;
                } else while (isdigit((unsigned char)*s) && k < 58) spec[k++] = *s++;
            }
            while (*s == 'l' || *s == 'h' || *s == 'z' || *s == 'j' || *s == 'L') s++;
            char conv = *s;
            if (!conv) { sb_puts(&out, spec); break; }
            const char *arg = ai < argc ? argv[ai] : 0;
            if (arg) { ai++; used_arg = 1; }
            char buf[512];
            char *dyn = 0;
            switch (conv) {
            case 'd': case 'i':
                spec[k++] = 'l'; spec[k++] = 'l'; spec[k++] = conv; spec[k] = 0;
                snprintf(buf, sizeof buf, spec, arg ? num_arg(arg, &bad) : 0LL);
                sb_puts(&out, buf);
                break;
            case 'u': case 'o': case 'x': case 'X':
                spec[k++] = 'l'; spec[k++] = 'l'; spec[k++] = conv; spec[k] = 0;
                snprintf(buf, sizeof buf, spec, (unsigned long long)(arg ? num_arg(arg, &bad) : 0));
                sb_puts(&out, buf);
                break;
            case 'c':
                spec[k++] = 'c'; spec[k] = 0;
                snprintf(buf, sizeof buf, spec, arg && *arg ? arg[0] : 0);
                if (arg && *arg) sb_puts(&out, buf);
                else sb_putn(&out, buf, strlen(buf) + (arg && !*arg ? 0 : 0));
                break;
            case 's': case 'b': {
                const char *str = arg ? arg : "";
                struct strbuf tmp = { 0, 0, 0 };
                sb_puts(&tmp, "");
                if (conv == 'b') {
                    for (const char *q = str; *q && !stop; q++) {
                        if (*q == '\\' && q[1]) q += escape(q + 1, &tmp, &stop, 1);
                        else sb_putc(&tmp, *q);
                    }
                    str = tmp.s;
                }
                spec[k++] = 's'; spec[k] = 0;
                if (asprintf(&dyn, spec, str) >= 0) { sb_puts(&out, dyn); free(dyn); }
                free(tmp.s);
                break;
            }
#ifndef __K36_NO_FLOAT
            case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': {
                spec[k++] = conv; spec[k] = 0;
                double v = 0;
                if (arg) {
                    char *end;
                    v = strtod(arg, &end);
                    if (*end) { fprintf(stderr, "sh: printf: %s: invalid number\n", arg); bad = 1; }
                }
                snprintf(buf, sizeof buf, spec, v);
                sb_puts(&out, buf);
                break;
            }
#endif
            default:
                fprintf(stderr, "sh: printf: %%%c: invalid conversion\n", conv);
                free(out.s);
                return 1;
            }
        }
        if (!used_arg) break;
    } while (ai < argc && !stop);
    fwrite(out.s, 1, out.len, stdout);
    free(out.s);
    fflush(stdout);
    return bad;
}

/* ---- directories ------------------------------------------------------------------------- */
static int bi_cd(int argc, char **argv) {
    int i = 1;
    while (i < argc && (!strcmp(argv[i], "-L") || !strcmp(argv[i], "-P"))) i++;
    if (i < argc && !strcmp(argv[i], "--")) i++;
    if (argc - i > 1) { fprintf(stderr, "sh: cd: too many arguments\n"); return 1; }
    const char *dir = i < argc ? argv[i] : var_get("HOME");
    int print = 0;
    if (!dir || !*dir) {
        if (i < argc) dir = ".";
        else { fprintf(stderr, "sh: cd: HOME not set\n"); return 1; }
    }
    if (!strcmp(dir, "-")) {
        dir = var_get("OLDPWD");
        if (!dir) { fprintf(stderr, "sh: cd: OLDPWD not set\n"); return 1; }
        print = 1;
    }
    char old[PATH_MAX];
    if (!getcwd(old, sizeof old)) {
        const char *p = var_get("PWD");
        snprintf(old, sizeof old, "%s", p ? p : "");
    }
    if (chdir(dir) < 0) {
        fprintf(stderr, "sh: cd: %s: %s\n", dir, strerror(errno));
        return 1;
    }
    char now[PATH_MAX];
    if (getcwd(now, sizeof now)) var_set("PWD", now, 0);
    var_set("OLDPWD", old, 0);
    if (print) printf("%s\n", now);
    return 0;
}

static int bi_pwd(int argc, char **argv) {
    (void)argc; (void)argv;
    char buf[PATH_MAX];
    if (!getcwd(buf, sizeof buf)) { fprintf(stderr, "sh: pwd: %s\n", strerror(errno)); return 1; }
    printf("%s\n", buf);
    return 0;
}

/* ---- leaving -------------------------------------------------------------------------------- */
static int bi_exit(int argc, char **argv) {
    long v = sh.status;
    if (argc > 2) { fprintf(stderr, "sh: exit: too many arguments\n"); return 1; }
    if (argc == 2 && parse_int(argv[1], &v) < 0) {
        fprintf(stderr, "sh: exit: %s: numeric argument required\n", argv[1]);
        v = 2;
    }
    if (sh.interactive) fprintf(stderr, "exit\n");
    sh_exit((int)v);
}

static int bi_return(int argc, char **argv) {
    long v = sh.status;
    if (argc > 1 && parse_int(argv[1], &v) < 0) {
        fprintf(stderr, "sh: return: %s: numeric argument required\n", argv[1]);
        v = 2;
    }
    if (!sh.func_depth) {
        /* "return" in a sourced script ends the script */
        if (sh.source) { sh.returning = 1; return (int)(v & 0xff); }
        fprintf(stderr, "sh: return: can only `return' from a function or sourced script\n");
        return 1;
    }
    sh.returning = 1;
    return (int)(v & 0xff);
}

static int loop_ctl(int argc, char **argv, int *which) {
    long n = 1;
    if (argc > 1 && (parse_int(argv[1], &n) < 0 || n < 1)) {
        fprintf(stderr, "sh: %s: %s: loop count out of range\n", argv[0], argv[1]);
        return 1;
    }
    if (!sh.loop_depth) return 0;   /* outside a loop: ignored, like bash */
    if (n > sh.loop_depth) n = sh.loop_depth;
    *which = (int)n;
    return 0;
}
static int bi_break(int argc, char **argv) { return loop_ctl(argc, argv, &sh.breaking); }
static int bi_continue(int argc, char **argv) { return loop_ctl(argc, argv, &sh.continuing); }

/* ---- variables ------------------------------------------------------------------------------ */
static int assign_args(int argc, char **argv, int flags, const char *name) {
    int st = 0;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-' && i == 1) {
            if (!strcmp(argv[i], "-p")) { var_print(1); continue; }
            if (!strcmp(argv[i], "--")) continue;
        }
        char *eq = strchr(argv[i], '=');
        size_t nl = eq ? (size_t)(eq - argv[i]) : strlen(argv[i]);
        if (!is_name(argv[i], nl)) {
            fprintf(stderr, "sh: %s: `%s': not a valid identifier\n", name, argv[i]);
            st = 1;
            continue;
        }
        char *n = xstrndup(argv[i], nl);
        if (flags == -1) {                       /* local */
            var_make_local(n);
            if (eq) { if (var_set(n, eq + 1, 0) < 0) st = 1; }
            else if (!var_get(n)) var_unset(n);
        } else if (eq) {
            if (var_set(n, eq + 1, flags) < 0) st = 1;
        } else {
            var_set_flags(n, flags);
        }
        free(n);
    }
    return st;
}

static int bi_export(int argc, char **argv) {
    if (argc == 1) { var_print(1); return 0; }
    return assign_args(argc, argv, V_EXPORT, "export");
}

static int bi_readonly(int argc, char **argv) {
    if (argc == 1 || (argc == 2 && !strcmp(argv[1], "-p"))) return 0;
    return assign_args(argc, argv, V_READONLY, "readonly");
}

static int bi_local(int argc, char **argv) {
    if (!sh.func_depth) { fprintf(stderr, "sh: local: can only be used in a function\n"); return 1; }
    return assign_args(argc, argv, -1, "local");
}

static int bi_unset(int argc, char **argv) {
    int funcs = 0, st = 0, i = 1;
    for (; i < argc && argv[i][0] == '-'; i++) {
        if (!strcmp(argv[i], "-f")) funcs = 1;
        else if (!strcmp(argv[i], "-v")) funcs = 0;
        else if (!strcmp(argv[i], "--")) { i++; break; }
        else return usage("unset", "[-f] [-v] NAME...");
    }
    for (; i < argc; i++) {
        if (funcs) { func_unset(argv[i]); continue; }
        if (!is_name(argv[i], strlen(argv[i]))) {
            fprintf(stderr, "sh: unset: `%s': not a valid identifier\n", argv[i]);
            st = 1;
            continue;
        }
        int existed = var_get(argv[i]) != 0 || var_flags(argv[i]);
        if (var_unset(argv[i]) < 0) st = 1;
        else if (!existed) func_unset(argv[i]);   /* no such variable: try a function */
    }
    return st;
}

static int bi_shift(int argc, char **argv) {
    long n = 1;
    if (argc > 1 && (parse_int(argv[1], &n) < 0 || n < 0)) {
        fprintf(stderr, "sh: shift: %s: numeric argument required\n", argv[1]);
        return 1;
    }
    if (n > pos.n) { fprintf(stderr, "sh: shift: shift count out of range\n"); return 1; }
    for (int i = 0; i < n; i++) free(pos.v[i]);
    memmove(pos.v, pos.v + n, sizeof *pos.v * (size_t)(pos.n - n + 1));
    pos.n -= (int)n;
    return 0;
}

static const struct { const char *name; char letter; int *flag; } options[] = {
    { "errexit", 'e', &sh.errexit }, { "noglob", 'f', &sh.noglob }, { "monitor", 'm', &sh.monitor },
    { "noexec", 'n', &sh.noexec }, { "nounset", 'u', &sh.nounset }, { "verbose", 'v', &sh.verbose },
    { "xtrace", 'x', &sh.xtrace }, { 0, 0, 0 },
};

int set_option(char letter, const char *name, int on);
int set_option(char letter, const char *name, int on) {
    for (int i = 0; options[i].name; i++)
        if ((letter && options[i].letter == letter) || (name && !strcmp(options[i].name, name))) {
            if (options[i].flag == &sh.monitor && on && sh.tty_fd < 0) return 0;
            *options[i].flag = on;
            return 0;
        }
    return -1;
}

static int bi_set(int argc, char **argv) {
    if (argc == 1) { var_print(0); return 0; }
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--")) { i++; pos_set(argc - i, argv + i); return 0; }
        if ((a[0] != '-' && a[0] != '+') || !a[1]) break;
        int on = a[0] == '-';
        if (!strcmp(a + 1, "o")) {
            if (i + 1 >= argc) {
                for (int k = 0; options[k].name; k++)
                    printf(on ? "%-15s %s\n" : "set %so %s\n", on ? options[k].name : (*options[k].flag ? "-" : "+"),
                           on ? (*options[k].flag ? "on" : "off") : options[k].name);
                return 0;
            }
            if (set_option(0, argv[++i], on) < 0) {
                fprintf(stderr, "sh: set: %s: invalid option name\n", argv[i]);
                return 2;
            }
            continue;
        }
        for (const char *o = a + 1; *o; o++)
            if (set_option(*o, 0, on) < 0) {
                fprintf(stderr, "sh: set: %c%c: invalid option\n", a[0], *o);
                return 2;
            }
    }
    if (i < argc) pos_set(argc - i, argv + i);
    return 0;
}

/* ---- read ------------------------------------------------------------------------------------- */
static int bi_read(int argc, char **argv) {
    int raw = 0, i = 1;
    const char *prompt = 0;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (!strcmp(argv[i], "--")) { i++; break; }
        for (const char *o = argv[i] + 1; *o; o++) {
            if (*o == 'r') raw = 1;
            else if (*o == 'p') {
                if (o[1]) { prompt = o + 1; break; }
                if (i + 1 >= argc) return usage("read", "[-r] [-p PROMPT] [NAME...]");
                prompt = argv[++i];
                break;
            } else return usage("read", "[-r] [-p PROMPT] [NAME...]");
        }
    }
    if (prompt && isatty(0)) { fputs(prompt, stderr); fflush(stderr); }
    /* Read one byte at a time so that no input beyond the line is consumed (the rest
     * belongs to whatever reads the descriptor next). Each character remembers whether it
     * was escaped by a backslash, which makes it immune to field splitting. */
    struct strbuf line = { 0, 0, 0 };
    struct strbuf esc = { 0, 0, 0 };
    sb_puts(&line, "");
    sb_puts(&esc, "");
    int got_eof = 0, any = 0;
    for (;;) {
        char c;
        ssize_t r = read(0, &c, 1);
        if (r < 0 && errno == EINTR) { if (sh.interrupted) { free(line.s); free(esc.s); return 130; } continue; }
        if (r <= 0) { got_eof = 1; break; }
        any = 1;
        if (c == '\n') break;
        if (!raw && c == '\\') {
            r = read(0, &c, 1);
            if (r <= 0) { got_eof = 1; break; }
            if (c == '\n') continue;     /* line continuation */
            sb_putc(&line, c);
            sb_putc(&esc, 1);
            continue;
        }
        if (c == 0) continue;
        sb_putc(&line, c);
        sb_putc(&esc, 0);
    }
    const char *ifs = var_get("IFS");
    if (!ifs) ifs = " \t\n";
    int nvars = argc - i;
    char *const *names = argv + i;
    char *reply[] = { "REPLY" };
    if (nvars == 0) {
        var_set("REPLY", line.s, 0);
        free(line.s);
        free(esc.s);
        return got_eof ? 1 : 0;
    }
    (void)reply;
    size_t p = 0, n = line.len;
#define IS_IFS(k) (!esc.s[k] && strchr(ifs, line.s[k]) && line.s[k])
#define IS_WS(k) (IS_IFS(k) && (line.s[k] == ' ' || line.s[k] == '\t' || line.s[k] == '\n'))
    while (p < n && IS_WS(p)) p++;
    for (int v = 0; v < nvars; v++) {
        if (!is_name(names[v], strlen(names[v]))) {
            fprintf(stderr, "sh: read: `%s': not a valid identifier\n", names[v]);
            free(line.s);
            free(esc.s);
            return 2;
        }
        size_t start = p;
        if (v == nvars - 1) {
            /* the last variable takes the rest, minus trailing IFS white space */
            size_t end = n;
            while (end > start && IS_WS(end - 1)) end--;
            char *val = xstrndup(line.s + start, end - start);
            var_set(names[v], val, 0);
            free(val);
            break;
        }
        while (p < n && !IS_IFS(p)) p++;
        char *val = xstrndup(line.s + start, p - start);
        var_set(names[v], val, 0);
        free(val);
        /* skip the delimiter: white space, at most one non-white IFS char, white space */
        while (p < n && IS_WS(p)) p++;
        if (p < n && IS_IFS(p) && !IS_WS(p)) { p++; while (p < n && IS_WS(p)) p++; }
    }
#undef IS_IFS
#undef IS_WS
    free(line.s);
    free(esc.s);
    return got_eof ? 1 : (any ? 0 : 1);
}

/* ---- test / [ --------------------------------------------------------------------------------- */
struct targs { char **v; int n, i; int err; };

static int t_unary_op(const char *s) {
    return s[0] == '-' && s[1] && !s[2] && strchr("bcdefghLnprsStuwxzOG", s[1]);
}
static int t_binary_op(const char *s) {
    static const char *const ops[] = { "=", "==", "!=", "<", ">", "-eq", "-ne", "-lt", "-le", "-gt",
                                       "-ge", "-nt", "-ot", "-ef", 0 };
    for (int i = 0; ops[i]; i++) if (!strcmp(s, ops[i])) return 1;
    return 0;
}

static long long t_int(struct targs *t, const char *s) {
    const char *p = s;
    while (isspace((unsigned char)*p)) p++;
    char *end;
    errno = 0;
    long long v = strtoll(p, &end, 10);
    while (isspace((unsigned char)*end)) end++;
    if (!*p || *end || errno) {
        fprintf(stderr, "sh: test: %s: integer expression expected\n", s);
        t->err = 1;
    }
    return v;
}

static int t_unary(struct targs *t, const char *op, const char *a) {
    struct stat st;
    switch (op[1]) {
    case 'n': return *a != 0;
    case 'z': return *a == 0;
    case 't': { long fd; return parse_int(a, &fd) == 0 && isatty((int)fd); }
    case 'h': case 'L': return lstat(a, &st) == 0 && S_ISLNK(st.st_mode);
    case 'r': return access(a, R_OK) == 0;
    case 'w': return access(a, W_OK) == 0;
    case 'x': return access(a, X_OK) == 0;
    }
    if (stat(a, &st) < 0) return 0;
    switch (op[1]) {
    case 'e': return 1;
    case 'f': return S_ISREG(st.st_mode);
    case 'd': return S_ISDIR(st.st_mode);
    case 'b': return S_ISBLK(st.st_mode);
    case 'c': return S_ISCHR(st.st_mode);
    case 'p': return S_ISFIFO(st.st_mode);
    case 'S': return S_ISSOCK(st.st_mode);
    case 's': return st.st_size > 0;
    case 'g': return (st.st_mode & S_ISGID) != 0;
    case 'u': return (st.st_mode & S_ISUID) != 0;
    case 'O': return st.st_uid == geteuid();
    case 'G': return st.st_gid == getegid();
    }
    (void)t;
    return 0;
}

static int t_binary(struct targs *t, const char *a, const char *op, const char *b) {
    if (!strcmp(op, "=") || !strcmp(op, "==")) return !strcmp(a, b);
    if (!strcmp(op, "!=")) return strcmp(a, b) != 0;
    if (!strcmp(op, "<")) return strcmp(a, b) < 0;
    if (!strcmp(op, ">")) return strcmp(a, b) > 0;
    if (!strcmp(op, "-nt") || !strcmp(op, "-ot") || !strcmp(op, "-ef")) {
        struct stat sa, sb;
        int ha = stat(a, &sa) == 0, hb = stat(b, &sb) == 0;
        if (!strcmp(op, "-ef")) return ha && hb && sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino;
        long long ta = ha ? sa.st_mtim.tv_sec * 1000000000LL + sa.st_mtim.tv_nsec : 0;
        long long tb = hb ? sb.st_mtim.tv_sec * 1000000000LL + sb.st_mtim.tv_nsec : 0;
        if (!strcmp(op, "-nt")) return ha && (!hb || ta > tb);
        return hb && (!ha || ta < tb);
    }
    long long x = t_int(t, a), y = t_int(t, b);
    if (!strcmp(op, "-eq")) return x == y;
    if (!strcmp(op, "-ne")) return x != y;
    if (!strcmp(op, "-lt")) return x < y;
    if (!strcmp(op, "-le")) return x <= y;
    if (!strcmp(op, "-gt")) return x > y;
    return x >= y;
}

static int t_or(struct targs *t);

static const char *t_next(struct targs *t) { return t->i < t->n ? t->v[t->i] : 0; }

static int t_primary(struct targs *t) {
    const char *a = t_next(t);
    if (!a) { fprintf(stderr, "sh: test: argument expected\n"); t->err = 1; return 0; }
    int left = t->n - t->i;
    /* binary operators take precedence when three arguments are available */
    if (left >= 3 && t_binary_op(t->v[t->i + 1])) {
        t->i += 3;
        return t_binary(t, a, t->v[t->i - 2], t->v[t->i - 1]);
    }
    if (!strcmp(a, "!")) { t->i++; return !t_primary(t); }
    if (!strcmp(a, "(") && left >= 2) {
        t->i++;
        int r = t_or(t);
        if (!t_next(t) || strcmp(t_next(t), ")")) { fprintf(stderr, "sh: test: `)' expected\n"); t->err = 1; return 0; }
        t->i++;
        return r;
    }
    if (left >= 2 && t_unary_op(a)) {
        t->i += 2;
        return t_unary(t, a, t->v[t->i - 1]);
    }
    t->i++;
    return *a != 0;
}

static int t_and(struct targs *t) {
    int r = t_primary(t);
    while (t_next(t) && !strcmp(t_next(t), "-a")) { t->i++; int s = t_primary(t); r = r && s; }
    return r;
}

static int t_or(struct targs *t) {
    int r = t_and(t);
    while (t_next(t) && !strcmp(t_next(t), "-o")) { t->i++; int s = t_and(t); r = r || s; }
    return r;
}

int bi_test(int argc, char **argv) {
    if (!strcmp(argv[0], "[")) {
        if (strcmp(argv[argc - 1], "]")) { fprintf(stderr, "sh: [: missing `]'\n"); return 2; }
        argc--;
    }
    struct targs t = { argv + 1, argc - 1, 0, 0 };
    if (t.n == 0) return 1;
    int r;
    /* POSIX rules for small argument counts avoid ambiguities like  [ "!" = "!" ] */
    if (t.n == 1) r = *t.v[0] != 0;
    else if (t.n == 2 && !strcmp(t.v[0], "!")) r = !*t.v[1];
    else if (t.n == 2 && t_unary_op(t.v[0])) r = t_unary(&t, t.v[0], t.v[1]);
    else if (t.n == 3 && t_binary_op(t.v[1])) r = t_binary(&t, t.v[0], t.v[1], t.v[2]);
    else if (t.n == 3 && !strcmp(t.v[0], "!")) { t.i = 1; r = !t_or(&t); }
    else if (t.n == 3 && !strcmp(t.v[0], "(") && !strcmp(t.v[2], ")")) r = *t.v[1] != 0;
    else {
        r = t_or(&t);
        if (!t.err && t.i < t.n) { fprintf(stderr, "sh: test: %s: unexpected argument\n", t.v[t.i]); t.err = 1; }
    }
    if (t.err) return 2;
    return !r;
}

/* ---- running things ---------------------------------------------------------------------------- */
int source_file(const char *path, int quiet_missing) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (!(quiet_missing && errno == ENOENT)) fprintf(stderr, "sh: %s: %s\n", path, strerror(errno));
        return quiet_missing && errno == ENOENT ? 0 : 1;
    }
    struct strbuf text = { 0, 0, 0 };
    sb_puts(&text, "");
    char buf[4096];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof buf);
        if (n < 0) {
            if (errno == EINTR) continue;
            fprintf(stderr, "sh: %s: %s\n", path, strerror(errno));
            close(fd);
            free(text.s);
            return 1;
        }
        if (n == 0) break;
        sb_putn(&text, buf, (size_t)n);
    }
    close(fd);
    if (memchr(text.s, 0, text.len)) {
        fprintf(stderr, "sh: %s: cannot execute binary file\n", path);
        free(text.s);
        return 126;
    }
    const char *saved_src = sh.source;
    int saved_line = sh.lineno;
    sh.source = path;
    int st = parse_and_run_string(text.s, path);
    sh.source = saved_src;
    sh.lineno = saved_line;
    if (!sh.func_depth) sh.returning = 0;
    free(text.s);
    return st;
}

static int bi_source(int argc, char **argv) {
    if (argc < 2) return usage(argv[0], "FILE [ARGUMENT...]");
    char path[PATH_MAX];
    const char *f = argv[1];
    if (!strchr(f, '/')) {
        if (find_command(f, path, sizeof path) != -1 || access(path, R_OK) == 0) {
            struct stat st;
            if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) f = path;
        }
    }
    struct posparams saved = pos;
    int set_args = argc > 2;
    if (set_args) { pos.n = 0; pos.v = 0; pos_set(argc - 2, argv + 2); }
    int st = source_file(f, 0);
    if (set_args) { pos_free(&pos); pos = saved; }
    return st;
}

static int bi_eval(int argc, char **argv) {
    struct strbuf b = { 0, 0, 0 };
    sb_puts(&b, "");
    for (int i = 1; i < argc; i++) {
        if (i > 1) sb_putc(&b, ' ');
        sb_puts(&b, argv[i]);
    }
    int st = parse_and_run_string(b.s, sh.source);
    free(b.s);
    return st;
}

static int bi_exec(int argc, char **argv) {
    if (argc < 2) return 0;   /* redirections were applied permanently by the executor */
    char path[PATH_MAX];
    const char *prog = argv[1];
    if (!strchr(prog, '/')) {
        if (find_command(prog, path, sizeof path) == -1) {
            fprintf(stderr, "sh: exec: %s: not found\n", prog);
            if (!sh.interactive) sh_exit(127);
            return 127;
        }
        prog = path;
    }
    le_restore_terminal();
    fflush(stdout);
    fflush(stderr);
    execve(prog, argv + 1, var_environ());
    fprintf(stderr, "sh: exec: %s: %s\n", argv[1], strerror(errno));
    if (!sh.interactive) sh_exit(126);
    return 126;
}

static int bi_command(int argc, char **argv) {
    int i = 1, v = 0, V = 0;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (!strcmp(argv[i], "-v")) v = 1;
        else if (!strcmp(argv[i], "-V")) V = 1;
        else if (!strcmp(argv[i], "-p")) continue;
        else if (!strcmp(argv[i], "--")) { i++; break; }
        else return usage("command", "[-v | -V] NAME [ARGUMENT...]");
    }
    if (i >= argc) return 0;
    if (v || V) {
        int st = 0;
        for (; i < argc; i++) {
            char path[PATH_MAX];
            if (alias_get(argv[i])) { if (v) printf("alias %s='%s'\n", argv[i], alias_get(argv[i])); else printf("%s is an alias\n", argv[i]); }
            else if (builtin_find(argv[i]) || func_get(argv[i])) printf(v ? "%s\n" : "%s is a shell builtin or function\n", argv[i]);
            else if (strchr(argv[i], '/') ? access(argv[i], X_OK) == 0 : find_command(argv[i], path, sizeof path) == 0)
                printf(v ? "%s\n" : "%s is %s\n", V ? argv[i] : (strchr(argv[i], '/') ? argv[i] : path),
                       strchr(argv[i], '/') ? argv[i] : path);
            else { if (V) fprintf(stderr, "sh: command: %s: not found\n", argv[i]); st = 1; }
        }
        return st;
    }
    const struct builtin *b = builtin_find(argv[i]);
    if (b) return b->fn(argc - i, argv + i);
    /* run the external program, bypassing functions */
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) { fprintf(stderr, "sh: fork: %s\n", strerror(errno)); return 1; }
    if (pid == 0) {
        sh.in_subshell++;
        char path[PATH_MAX];
        const char *prog = argv[i];
        if (!strchr(prog, '/')) {
            if (find_command(prog, path, sizeof path) == -1) {
                fprintf(stderr, "sh: %s: command not found\n", prog);
                _exit(127);
            }
            prog = path;
        }
        if (sh.interactive) { signal(SIGINT, SIG_DFL); signal(SIGQUIT, SIG_DFL); }
        execve(prog, argv + i, var_environ());
        fprintf(stderr, "sh: %s: %s\n", argv[i], strerror(errno));
        _exit(126);
    }
    int st;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
}

static const char *const keywords[] = { "if", "then", "else", "elif", "fi", "case", "esac", "for", "while",
                                        "until", "do", "done", "in", "{", "}", "!", "function", 0 };

static int describe_cmd(const char *name, int path_only, int all) {
    char path[PATH_MAX];
    int found = 0;
    if (!path_only) {
        if (alias_get(name)) { printf("%s is aliased to `%s'\n", name, alias_get(name)); found = 1; if (!all) return 0; }
        for (int k = 0; keywords[k]; k++)
            if (!strcmp(keywords[k], name)) { printf("%s is a shell keyword\n", name); found = 1; if (!all) return 0; }
        if (func_get(name)) { printf("%s is a function\n", name); found = 1; if (!all) return 0; }
        if (builtin_find(name)) { printf("%s is a shell builtin\n", name); found = 1; if (!all) return 0; }
    }
    if (strchr(name, '/')) {
        if (access(name, X_OK) == 0) { printf(path_only ? "%s\n" : "%s is %s\n", name, name); return 0; }
    } else if (find_command(name, path, sizeof path) == 0) {
        if (path_only) printf("%s\n", path);
        else printf("%s is %s\n", name, path);
        return 0;
    }
    if (found) return 0;
    if (!path_only) fprintf(stderr, "sh: type: %s: not found\n", name);
    return 1;
}

static int bi_type(int argc, char **argv) {
    int st = 0, i = 1, path_only = 0, all = 0;
    for (; i < argc && argv[i][0] == '-'; i++) {
        if (!strcmp(argv[i], "-p") || !strcmp(argv[i], "-P")) path_only = 1;
        else if (!strcmp(argv[i], "-a")) all = 1;
        else break;
    }
    for (; i < argc; i++) if (describe_cmd(argv[i], path_only, all)) st = 1;
    return st;
}

static int bi_wait(int argc, char **argv) {
    if (argc == 1) return jobs_wait_all();
    int st = 0;
    for (int i = 1; i < argc; i++) {
        pid_t pid;
        if (argv[i][0] == '%') {
            int pg = job_pid_from_spec(argv[i]);
            if (!pg) { fprintf(stderr, "sh: wait: %s: no such job\n", argv[i]); st = 127; continue; }
            pid = -pg;
        } else {
            long v;
            if (parse_int(argv[i], &v) < 0 || v <= 0) {
                fprintf(stderr, "sh: wait: `%s': not a pid or valid job spec\n", argv[i]);
                st = 2;
                continue;
            }
            pid = (pid_t)v;
        }
        st = jobs_wait_pid(pid);
    }
    return st;
}

static int bi_jobs(int argc, char **argv) { (void)argc; (void)argv; jobs_print(); return 0; }
static int bi_fg(int argc, char **argv) { return jobs_fg(argc > 1 ? argv[1] : 0, 0); }
static int bi_bg(int argc, char **argv) { return jobs_fg(argc > 1 ? argv[1] : 0, 1); }

static int bi_kill(int argc, char **argv) {
    int sig = SIGTERM, i = 1;
    if (argc < 2) return usage("kill", "[-s SIGNAL | -SIGNAL] PID|%JOB... or kill -l");
    if (!strcmp(argv[1], "-l")) {
        if (argc > 2) {
            long n;
            if (parse_int(argv[2], &n) == 0) {
                if (n > 128) n -= 128;
                const char *nm = sig_name((int)n);
                if (!nm) { fprintf(stderr, "sh: kill: %s: invalid signal\n", argv[2]); return 1; }
                printf("%s\n", nm);
                return 0;
            }
            int s = sig_number(argv[2]);
            if (s < 0) { fprintf(stderr, "sh: kill: %s: invalid signal\n", argv[2]); return 1; }
            printf("%d\n", s);
            return 0;
        }
        for (int s = 1; s < 32; s++) printf("%2d) SIG%-8s%s", s, sig_name(s), s % 5 == 0 || s == 31 ? "\n" : " ");
        return 0;
    }
    if (!strcmp(argv[1], "-s") || !strcmp(argv[1], "-n")) {
        if (argc < 3) return usage("kill", "-s SIGNAL PID...");
        sig = sig_number(argv[2]);
        i = 3;
    } else if (argv[1][0] == '-' && argv[1][1] && strcmp(argv[1], "--")) {
        sig = sig_number(argv[1] + 1);
        i = 2;
    } else if (!strcmp(argv[1], "--")) {
        i = 2;
    }
    if (sig < 0) { fprintf(stderr, "sh: kill: %s: invalid signal specification\n", argv[i - 1]); return 1; }
    if (i >= argc) return usage("kill", "[-s SIGNAL | -SIGNAL] PID|%JOB... or kill -l");
    int st = 0;
    for (; i < argc; i++) {
        pid_t pid;
        if (argv[i][0] == '%') {
            pid = job_pid_from_spec(argv[i]);
            if (!pid) { fprintf(stderr, "sh: kill: %s: no such job\n", argv[i]); st = 1; continue; }
        } else {
            long v;
            if (parse_int(argv[i], &v) < 0) {
                fprintf(stderr, "sh: kill: %s: arguments must be process or job IDs\n", argv[i]);
                st = 1;
                continue;
            }
            pid = (pid_t)v;
        }
        if (kill(pid, sig) < 0) {
            fprintf(stderr, "sh: kill: (%s) - %s\n", argv[i], strerror(errno));
            st = 1;
        }
    }
    return st;
}

static int bi_umask(int argc, char **argv) {
    int sym = argc > 1 && !strcmp(argv[1], "-S");
    int i = sym ? 2 : 1;
    if (i >= argc) {
        mode_t m = umask(0);
        umask(m);
        if (sym) {
            mode_t a = ~m & 0777;
            printf("u=%s%s%s,g=%s%s%s,o=%s%s%s\n", a & 0400 ? "r" : "", a & 0200 ? "w" : "", a & 0100 ? "x" : "",
                   a & 040 ? "r" : "", a & 020 ? "w" : "", a & 010 ? "x" : "",
                   a & 04 ? "r" : "", a & 02 ? "w" : "", a & 01 ? "x" : "");
        } else {
            printf("%04o\n", (unsigned)m);
        }
        return 0;
    }
    char *end;
    long m = strtol(argv[i], &end, 8);
    if (*end || m < 0 || m > 0777) {
        fprintf(stderr, "sh: umask: %s: octal number out of range (symbolic modes are not supported)\n", argv[i]);
        return 1;
    }
    umask((mode_t)m);
    return 0;
}

static int bi_alias(int argc, char **argv) {
    if (argc == 1) { alias_print(0); return 0; }
    int st = 0;
    for (int i = 1; i < argc; i++) {
        char *eq = strchr(argv[i], '=');
        if (!eq) {
            if (alias_get(argv[i])) alias_print(argv[i]);
            else { fprintf(stderr, "sh: alias: %s: not found\n", argv[i]); st = 1; }
            continue;
        }
        char *name = xstrndup(argv[i], (size_t)(eq - argv[i]));
        alias_set(name, eq + 1);
        free(name);
    }
    return st;
}

static void collect_name(const char *name, void *arg) { sv_push(arg, xstrdup(name)); }

static int bi_unalias(int argc, char **argv) {
    if (argc < 2) return usage("unalias", "[-a] NAME...");
    if (!strcmp(argv[1], "-a")) {
        struct strvec names = { 0, 0, 0 };
        alias_list(collect_name, &names);   /* collect first: removing while iterating is unsafe */
        for (int k = 0; k < names.n; k++) alias_unset(names.v[k]);
        sv_free(&names);
        return 0;
    }
    int st = 0;
    for (int i = 1; i < argc; i++)
        if (alias_unset(argv[i]) < 0) { fprintf(stderr, "sh: unalias: %s: not found\n", argv[i]); st = 1; }
    return st;
}

static int bi_history(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "-c")) { hist_clear(); return 0; }
    hist_print();
    return 0;
}

static int bi_getopts(int argc, char **argv) {
    if (argc < 3) return usage("getopts", "OPTSTRING NAME [ARG...]");
    const char *spec = argv[1], *name = argv[2];
    char **args = argc > 3 ? argv + 3 : pos.v;
    int nargs = argc > 3 ? argc - 3 : pos.n;
    const char *oi = var_get("OPTIND");
    long optind = oi ? atol(oi) : 1;
    if (optind < 1) optind = 1;
    static int sub = 1;          /* position inside a group like -abc */
    static long last_optind = -1;
    if (optind != last_optind) sub = 1;
    int silent = spec[0] == ':';
    char ch[2] = { 0, 0 };
    if (optind > nargs || !args[optind - 1] || args[optind - 1][0] != '-' || !args[optind - 1][1] ||
        !strcmp(args[optind - 1], "--")) {
        if (optind <= nargs && args[optind - 1] && !strcmp(args[optind - 1], "--")) optind++;
        var_set_int("OPTIND", optind);
        last_optind = optind;
        var_set(name, "?", 0);
        var_unset("OPTARG");
        sub = 1;
        return 1;
    }
    const char *a = args[optind - 1];
    char c = a[sub];
    const char *p = strchr(spec + silent, c);
    ch[0] = c;
    int next_sub = sub + 1;
    if (!p || c == ':') {
        if (silent) { var_set("OPTARG", ch, 0); }
        else { fprintf(stderr, "sh: illegal option -- %c\n", c); var_unset("OPTARG"); }
        var_set(name, "?", 0);
    } else if (p[1] == ':') {
        if (a[sub + 1]) { var_set("OPTARG", a + sub + 1, 0); }
        else if (optind < nargs) { var_set("OPTARG", args[optind], 0); optind++; }
        else {
            if (silent) { var_set(name, ":", 0); var_set("OPTARG", ch, 0); }
            else { fprintf(stderr, "sh: option requires an argument -- %c\n", c); var_set(name, "?", 0); var_unset("OPTARG"); }
            optind++;
            sub = 1;
            var_set_int("OPTIND", optind);
            last_optind = optind;
            return 0;
        }
        next_sub = 0;
        var_set(name, ch, 0);
    } else {
        var_set(name, ch, 0);
        var_unset("OPTARG");
    }
    if (next_sub == 0 || !a[next_sub]) { optind++; sub = 1; }
    else sub = next_sub;
    var_set_int("OPTIND", optind);
    last_optind = optind;
    return 0;
}

static void trap_handler(int sig) {
    if (sig > 0 && sig < 32) sh.trap_pending[sig] = 1;
}

static int bi_trap(int argc, char **argv) {
    if (argc == 1) {
        if (sh.exit_trap) printf("trap -- '%s' EXIT\n", sh.exit_trap);
        for (int i = 1; i < 32; i++) if (sh.traps[i]) printf("trap -- '%s' %s\n", sh.traps[i], sig_name(i));
        return 0;
    }
    int i = 1;
    const char *action = argv[1];
    if (!strcmp(action, "--")) action = argv[++i];
    if (!action) return usage("trap", "[ACTION] SIGNAL...");
    int reset = !strcmp(action, "-");
    int sigstart = i + 1;
    /* "trap SIG" (a single number) resets, like POSIX "trap N" */
    if (argc - i == 1 && sig_number(action) >= 0) { reset = 1; sigstart = i; }
    int st = 0;
    for (int k = sigstart; k < argc; k++) {
        int s = !strcmp(argv[k], "EXIT") ? 0 : sig_number(argv[k]);
        if (s < 0 || s >= 32 || s == SIGKILL || s == SIGSTOP) {
            fprintf(stderr, "sh: trap: %s: invalid signal specification\n", argv[k]);
            st = 1;
            continue;
        }
        if (s == 0) {
            free(sh.exit_trap);
            sh.exit_trap = reset ? 0 : xstrdup(action);
            continue;
        }
        free(sh.traps[s]);
        sh.traps[s] = 0;
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        if (reset) sa.sa_handler = (s == SIGINT && sh.interactive) ? trap_handler : SIG_DFL;
        else if (!*action) sa.sa_handler = SIG_IGN;
        else sa.sa_handler = trap_handler;
        if (!reset) sh.traps[s] = xstrdup(action);
        if (reset && s == SIGINT && sh.interactive) continue; /* the shell keeps its own handler */
        sigaction(s, &sa, 0);
    }
    return st;
}

static int bi_help(int argc, char **argv) {
    if (argc > 1) {
        int st = 0;
        for (int i = 1; i < argc; i++) {
            const struct builtin *b = builtin_find(argv[i]);
            if (b) printf("%s: %s\n", b->name, b->help);
            else { fprintf(stderr, "sh: help: no builtin `%s' (try `man'-style docs in /usr/share/doc)\n", argv[i]); st = 1; }
        }
        return st;
    }
    printf("kern36 shell. Builtin commands (`help NAME' for one):\n");
    for (const struct builtin *b = builtins; b->name; b++) printf("  %-10s %s\n", b->name, b->help);
    printf("Other commands are programs in $PATH (try `ls /bin'). The language and line\n"
           "editor are described in /usr/share/doc/shell.txt.\n");
    return 0;
}

const struct builtin builtins[] = {
    { ".", bi_source, 1, ". FILE [ARGS]: run commands from FILE in this shell" },
    { ":", bi_true, 1, ": [ARGS]: do nothing, successfully" },
    { "[", bi_test, 0, "[ EXPR ]: same as test" },
    { "alias", bi_alias, 0, "alias [NAME[=VALUE]...]: define or show aliases" },
    { "bg", bi_bg, 0, "bg [%JOB]: continue a stopped job in the background" },
    { "break", bi_break, 1, "break [N]: leave N enclosing loops" },
    { "cd", bi_cd, 0, "cd [DIR | -]: change directory (default $HOME)" },
    { "command", bi_command, 0, "command [-v|-V] NAME [ARGS]: run NAME ignoring functions" },
    { "continue", bi_continue, 1, "continue [N]: next iteration of the Nth enclosing loop" },
    { "echo", bi_echo, 0, "echo [-n] [-e] [ARGS]: print arguments" },
    { "eval", bi_eval, 1, "eval [ARGS]: run the arguments as a command" },
    { "exec", bi_exec, 1, "exec [COMMAND [ARGS]]: replace the shell; or apply redirections" },
    { "exit", bi_exit, 1, "exit [N]: leave the shell with status N" },
    { "export", bi_export, 1, "export [NAME[=VALUE]...]: put variables in the environment" },
    { "false", bi_false, 0, "false: fail" },
    { "fg", bi_fg, 0, "fg [%JOB]: bring a job to the foreground" },
    { "getopts", bi_getopts, 0, "getopts OPTSTRING NAME [ARGS]: parse options in scripts" },
    { "help", bi_help, 0, "help [NAME]: this list" },
    { "history", bi_history, 0, "history [-c]: show (or clear) command history" },
    { "jobs", bi_jobs, 0, "jobs: list background jobs" },
    { "kill", bi_kill, 0, "kill [-SIGNAL] PID|%JOB...: send a signal; kill -l lists signals" },
    { "local", bi_local, 0, "local NAME[=VALUE]...: variables local to a function" },
    { "printf", bi_printf, 0, "printf FORMAT [ARGS]: formatted output" },
    { "pwd", bi_pwd, 0, "pwd: print the current directory" },
    { "read", bi_read, 0, "read [-r] [-p PROMPT] [NAME...]: read a line into variables" },
    { "readonly", bi_readonly, 1, "readonly NAME[=VALUE]...: make variables unchangeable" },
    { "return", bi_return, 1, "return [N]: return from a function" },
    { "set", bi_set, 1, "set [-efnuvx] [-o OPT] [--] [ARGS]: options; positional parameters" },
    { "shift", bi_shift, 1, "shift [N]: drop the first N positional parameters" },
    { "source", bi_source, 0, "source FILE [ARGS]: same as ." },
    { "test", bi_test, 0, "test EXPR: evaluate a condition (-f FILE, A = B, N -lt M, ...)" },
    { "trap", bi_trap, 1, "trap [ACTION] SIGNAL...: run ACTION when a signal (or EXIT) occurs" },
    { "true", bi_true, 0, "true: succeed" },
    { "type", bi_type, 0, "type NAME...: tell how a name would be interpreted" },
    { "umask", bi_umask, 0, "umask [-S] [MODE]: show or set the file creation mask" },
    { "unalias", bi_unalias, 0, "unalias [-a] NAME...: remove aliases" },
    { "unset", bi_unset, 1, "unset [-f] [-v] NAME...: remove variables or functions" },
    { "wait", bi_wait, 0, "wait [PID|%JOB...]: wait for background jobs" },
    { 0, 0, 0, 0 },
};

const struct builtin *builtin_find(const char *name) {
    for (const struct builtin *b = builtins; b->name; b++)
        if (!strcmp(b->name, name)) return b;
    return 0;
}
