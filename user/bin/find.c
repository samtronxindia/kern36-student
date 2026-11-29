/* find - search for files in a directory tree.
 *   find [PATH...] [EXPRESSION]
 * Tests:   -name PATTERN  -iname PATTERN  -path PATTERN  -type [fdlpcbs]  -empty
 *          -newer FILE  -size [+-]N[ckMG]  -maxdepth N  -mindepth N  -true  -false
 * Actions: -print  -print0  -exec COMMAND {} ;  -exec COMMAND {} +  -delete  -prune
 * Operators (by precedence): ( EXPR )   ! EXPR / -not   EXPR [-a] EXPR   EXPR -o EXPR
 * Without an action, -print is implied. Symbolic links are not followed. Entries are
 * visited in directory order (pipe through sort for a stable listing). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <dirent.h>
#include <fnmatch.h>
#include <err.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include "util.h"

enum { E_AND, E_OR, E_NOT, E_NAME, E_INAME, E_PATH, E_TYPE, E_EMPTY, E_NEWER, E_SIZE, E_TRUE, E_FALSE,
       E_PRINT, E_PRINT0, E_EXEC, E_EXECPLUS, E_DELETE, E_PRUNE };

struct expr {
    int type;
    struct expr *a, *b;
    const char *arg;
    char typech;
    long long size;
    int size_cmp;          /* -1 less, 0 exact, 1 more */
    long long size_unit;
    struct timespec newer;
    char **cmd;            /* -exec argv (with "{}") */
    int ncmd;
    char **pending;        /* -exec ... + : collected paths */
    int npending;
    size_t pending_bytes;
};

static char **args;
static int nargs, ai;
static int has_action, maxdepth = -1, mindepth = 0, status, depth_first;
static int pruned;

static struct expr *new_expr(int t) {
    struct expr *e = calloc(1, sizeof *e);
    if (!e) errx(1, "out of memory");
    e->type = t;
    return e;
}

static struct expr *parse_or(void);

static const char *need_arg(const char *opt) {
    if (ai >= nargs) errx(1, "missing argument to '%s'", opt);
    return args[ai++];
}

static struct expr *parse_primary(void) {
    if (ai >= nargs) errx(1, "expected an expression");
    const char *t = args[ai++];
    struct expr *e;
    if (!strcmp(t, "(")) {
        e = parse_or();
        if (ai >= nargs || strcmp(args[ai], ")")) errx(1, "missing ')'");
        ai++;
        return e;
    }
    if (!strcmp(t, "!") || !strcmp(t, "-not")) {
        e = new_expr(E_NOT);
        e->a = parse_primary();
        return e;
    }
    if (!strcmp(t, "-name") || !strcmp(t, "-iname") || !strcmp(t, "-path") || !strcmp(t, "-wholename")) {
        e = new_expr(t[1] == 'n' ? E_NAME : t[1] == 'i' ? E_INAME : E_PATH);
        e->arg = need_arg(t);
        return e;
    }
    if (!strcmp(t, "-type")) {
        e = new_expr(E_TYPE);
        const char *a = need_arg(t);
        if (strlen(a) != 1 || !strchr("fdlpcbs", a[0])) errx(1, "unknown argument to -type: %s", a);
        e->typech = a[0];
        return e;
    }
    if (!strcmp(t, "-empty")) return new_expr(E_EMPTY);
    if (!strcmp(t, "-true")) return new_expr(E_TRUE);
    if (!strcmp(t, "-false")) return new_expr(E_FALSE);
    if (!strcmp(t, "-newer")) {
        e = new_expr(E_NEWER);
        const char *f = need_arg(t);
        struct stat st;
        if (stat(f, &st) < 0) err(1, "%s", f);
        e->newer = st.st_mtim;
        return e;
    }
    if (!strcmp(t, "-size")) {
        e = new_expr(E_SIZE);
        const char *a = need_arg(t);
        e->size_cmp = *a == '+' ? 1 : *a == '-' ? -1 : 0;
        if (*a == '+' || *a == '-') a++;
        char *end;
        e->size = strtoll(a, &end, 10);
        e->size_unit = 512;
        if (*end == 'c') e->size_unit = 1;
        else if (*end == 'k') e->size_unit = 1024;
        else if (*end == 'M') e->size_unit = 1024 * 1024;
        else if (*end == 'G') e->size_unit = 1024LL * 1024 * 1024;
        else if (*end == 'b' || !*end) e->size_unit = 512;
        else errx(1, "invalid -size argument '%s'", a);
        return e;
    }
    if (!strcmp(t, "-maxdepth") || !strcmp(t, "-mindepth")) {
        const char *a = need_arg(t);
        long long v = parse_count(a);
        if (v < 0) errx(1, "invalid argument '%s' to %s", a, t);
        if (t[2] == 'a') maxdepth = (int)v; else mindepth = (int)v;
        return new_expr(E_TRUE);
    }
    if (!strcmp(t, "-depth")) { depth_first = 1; return new_expr(E_TRUE); }
    if (!strcmp(t, "-print") || !strcmp(t, "-print0")) { has_action = 1; return new_expr(t[6] ? E_PRINT0 : E_PRINT); }
    if (!strcmp(t, "-delete")) { has_action = 1; depth_first = 1; return new_expr(E_DELETE); }
    if (!strcmp(t, "-prune")) return new_expr(E_PRUNE);
    if (!strcmp(t, "-exec")) {
        has_action = 1;
        e = new_expr(E_EXEC);
        int start = ai;
        while (ai < nargs && strcmp(args[ai], ";") && !(strcmp(args[ai], "+") == 0 && ai > start && !strcmp(args[ai - 1], "{}"))) ai++;
        if (ai >= nargs) errx(1, "missing argument to '-exec'");
        if (!strcmp(args[ai], "+")) e->type = E_EXECPLUS;
        e->ncmd = ai - start;
        if (!e->ncmd) errx(1, "missing argument to '-exec'");
        e->cmd = args + start;
        ai++;
        return e;
    }
    errx(1, "unknown predicate '%s'", t);
}

static struct expr *parse_and(void) {
    struct expr *l = parse_primary();
    while (ai < nargs && strcmp(args[ai], "-o") && strcmp(args[ai], "-or") && strcmp(args[ai], ")")) {
        if (!strcmp(args[ai], "-a") || !strcmp(args[ai], "-and")) ai++;
        struct expr *e = new_expr(E_AND);
        e->a = l;
        e->b = parse_primary();
        l = e;
    }
    return l;
}

static struct expr *parse_or(void) {
    struct expr *l = parse_and();
    while (ai < nargs && (!strcmp(args[ai], "-o") || !strcmp(args[ai], "-or"))) {
        ai++;
        struct expr *e = new_expr(E_OR);
        e->a = l;
        e->b = parse_and();
        l = e;
    }
    return l;
}

static int run_cmd(char **argv) {
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) { warn("fork"); return 1; }
    if (pid == 0) {
        execvp(argv[0], argv);
        warn("%s", argv[0]);
        _exit(127);
    }
    int st;
    while (waitpid(pid, &st, 0) < 0) if (errno != EINTR) return 1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}

static void flush_plus(struct expr *e) {
    if (!e->npending) return;
    char **argv = xmalloc(sizeof *argv * (size_t)(e->ncmd + e->npending + 1));
    int n = 0;
    for (int i = 0; i < e->ncmd - 1; i++) argv[n++] = e->cmd[i];    /* the last word is "{}" */
    for (int i = 0; i < e->npending; i++) argv[n++] = e->pending[i];
    argv[n] = 0;
    if (run_cmd(argv)) status = 1;
    for (int i = 0; i < e->npending; i++) free(e->pending[i]);
    e->npending = 0;
    e->pending_bytes = 0;
    free(argv);
}

static void flush_all(struct expr *e) {
    if (!e) return;
    if (e->type == E_EXECPLUS) flush_plus(e);
    flush_all(e->a);
    flush_all(e->b);
}

static const char *base_of(const char *path) {
    size_t l = strlen(path);
    while (l > 1 && path[l - 1] == '/') l--;
    const char *s = path + l;
    while (s > path && s[-1] != '/') s--;
    return s;
}

static int eval(struct expr *e, const char *path, const struct stat *st) {
    switch (e->type) {
    case E_AND: return eval(e->a, path, st) && eval(e->b, path, st);
    case E_OR: return eval(e->a, path, st) || eval(e->b, path, st);
    case E_NOT: return !eval(e->a, path, st);
    case E_TRUE: return 1;
    case E_FALSE: return 0;
    case E_NAME: case E_INAME: {
        char b[1024];
        const char *s = base_of(path);
        size_t l = strlen(s);
        while (l > 1 && s[l - 1] == '/') l--;
        if (l >= sizeof b) l = sizeof b - 1;
        memcpy(b, s, l);
        b[l] = 0;
        if (!strcmp(path, "/")) strcpy(b, "/");
        return fnmatch(e->arg, b, e->type == E_INAME ? FNM_CASEFOLD : 0) == 0;
    }
    case E_PATH: return fnmatch(e->arg, path, 0) == 0;
    case E_TYPE: {
        mode_t m = st->st_mode;
        switch (e->typech) {
        case 'f': return S_ISREG(m);
        case 'd': return S_ISDIR(m);
        case 'l': return S_ISLNK(m);
        case 'p': return S_ISFIFO(m);
        case 'c': return S_ISCHR(m);
        case 'b': return S_ISBLK(m);
        case 's': return S_ISSOCK(m);
        }
        return 0;
    }
    case E_EMPTY:
        if (S_ISREG(st->st_mode)) return st->st_size == 0;
        if (S_ISDIR(st->st_mode)) {
            DIR *d = opendir(path);
            if (!d) return 0;
            struct dirent *de;
            int empty = 1;
            while ((de = readdir(d))) if (strcmp(de->d_name, ".") && strcmp(de->d_name, "..")) { empty = 0; break; }
            closedir(d);
            return empty;
        }
        return 0;
    case E_NEWER:
        return st->st_mtim.tv_sec > e->newer.tv_sec ||
               (st->st_mtim.tv_sec == e->newer.tv_sec && st->st_mtim.tv_nsec > e->newer.tv_nsec);
    case E_SIZE: {
        long long units = (st->st_size + e->size_unit - 1) / e->size_unit;
        if (e->size_unit == 1) units = st->st_size;
        return e->size_cmp > 0 ? units > e->size : e->size_cmp < 0 ? units < e->size : units == e->size;
    }
    case E_PRINT: printf("%s\n", path); return 1;
    case E_PRINT0: fputs(path, stdout); putchar(0); return 1;
    case E_PRUNE: pruned = 1; return 1;
    case E_DELETE:
        if ((S_ISDIR(st->st_mode) ? rmdir(path) : unlink(path)) < 0) {
            if (strcmp(path, ".")) { warn("cannot delete '%s'", path); status = 1; }
            return 0;
        }
        return 1;
    case E_EXEC: {
        char **argv = xmalloc(sizeof *argv * (size_t)(e->ncmd + 1));
        char **made = xmalloc(sizeof *made * (size_t)(e->ncmd + 1));
        int nm = 0;
        for (int i = 0; i < e->ncmd; i++) {
            const char *w = e->cmd[i], *b = strstr(w, "{}");
            if (!b) { argv[i] = (char *)w; continue; }
            /* replace every {} in the word with the path */
            size_t cap = strlen(w) + 1;
            for (const char *q = b; q; q = strstr(q + 2, "{}")) cap += strlen(path);
            char *s = xmalloc(cap), *o = s;
            for (const char *q = w; *q; ) {
                if (q[0] == '{' && q[1] == '}') { strcpy(o, path); o += strlen(path); q += 2; }
                else *o++ = *q++;
            }
            *o = 0;
            argv[i] = made[nm++] = s;
        }
        argv[e->ncmd] = 0;
        int r = run_cmd(argv);
        for (int i = 0; i < nm; i++) free(made[i]);
        free(made);
        free(argv);
        return r == 0;
    }
    case E_EXECPLUS:
        e->pending = xrealloc(e->pending, sizeof *e->pending * (size_t)(e->npending + 1));
        e->pending[e->npending++] = xstrdup(path);
        e->pending_bytes += strlen(path) + 1;
        if (e->npending >= 1000 || e->pending_bytes > 64 * 1024) flush_plus(e);
        return 1;
    }
    return 0;
}

static struct expr *root;

static void visit(const char *path, int depth) {
    struct stat st;
    if (lstat(path, &st) < 0) { warn("'%s'", path); status = 1; return; }
    pruned = 0;
    int matched_before = 0;
    if (!depth_first && depth >= mindepth) {
        int r = eval(root, path, &st);
        if (r && !has_action) printf("%s\n", path);
        matched_before = 1;
    }
    if (S_ISDIR(st.st_mode) && !pruned && (maxdepth < 0 || depth < maxdepth)) {
        DIR *d = opendir(path);
        if (!d) { warn("'%s'", path); status = 1; }
        else {
            char **names = 0;
            size_t n = 0, cap = 0;
            struct dirent *e;
            while ((e = readdir(d))) {
                if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
                if (n == cap) { cap = cap ? cap * 2 : 32; names = xrealloc(names, cap * sizeof *names); }
                names[n++] = xstrdup(e->d_name);
            }
            closedir(d);
            for (size_t i = 0; i < n; i++) {
                char *p = path_join(path, names[i]);
                if (!strcmp(path, ".") && 0) { free(p); p = xstrdup(names[i]); }
                visit(p, depth + 1);
                free(p);
                free(names[i]);
            }
            free(names);
        }
    }
    if (depth_first && !matched_before && depth >= mindepth) {
        int r = eval(root, path, &st);
        if (r && !has_action) printf("%s\n", path);
    }
}

int main(int argc, char **argv) {
    int i = 1;
    while (i < argc && (argv[i][0] != '-' || !argv[i][1]) && strcmp(argv[i], "(") && strcmp(argv[i], "!")) i++;
    char **paths = argv + 1;
    int npaths = i - 1;
    args = argv + i;
    nargs = argc - i;
    root = nargs ? parse_or() : new_expr(E_TRUE);
    if (ai < nargs) errx(1, "unexpected '%s'", args[ai]);
    char *dot[] = { ".", 0 };
    if (!npaths) { paths = dot; npaths = 1; }
    for (int k = 0; k < npaths; k++) visit(paths[k], 0);
    flush_all(root);
    if (fflush(stdout) == EOF) err(1, "write error");
    return status;
}
