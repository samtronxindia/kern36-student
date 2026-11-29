/* edit - a small ed-like line editor (the kernel shell's "edit", now a program).
 *   edit FILE
 * The file is a list of lines in memory; commands use line numbers ('$' = last line):
 *   p [N [M]]  print lines with numbers        a      append lines at the end
 *   i N        insert lines before line N       r N    replace line N
 *   d N [M]    delete lines N..M                 / TEXT find lines containing TEXT
 *   s N OLD NEW  replace OLD by NEW in line N    w      write    q  quit   q!  quit anyway
 *   wq         write and quit                    h      help
 * Text input (a, i) ends with a line containing only "." (or end of input).
 * End of input in command mode quits like q: with unsaved changes it does NOT save, prints
 * a message and exits with status 1. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <err.h>
#include "util.h"

static char **line;
static int n, cap, dirty;

static void insert(int at, const char *s) {
    if (n == cap) { cap = cap ? cap * 2 : 64; line = xrealloc(line, sizeof *line * (size_t)cap); }
    memmove(line + at + 1, line + at, sizeof *line * (size_t)(n - at));
    line[at] = xstrdup(s);
    n++;
    dirty = 1;
}

static void delete(int at) {
    free(line[at]);
    memmove(line + at, line + at + 1, sizeof *line * (size_t)(n - at - 1));
    n--;
    dirty = 1;
}

static int load(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return errno == ENOENT ? 1 : -1;
    char *l = 0;
    size_t c = 0;
    ssize_t k;
    int nonl = 0;
    while ((k = getline(&l, &c, f)) >= 0) {
        nonl = !(k && l[k - 1] == '\n');
        if (!nonl) l[k - 1] = 0;
        insert(n, l);
    }
    free(l);
    int e = ferror(f);
    fclose(f);
    dirty = 0;
    if (nonl) printf("(no newline at end of file; one will be added)\n");
    return e ? -1 : 0;
}

static int save(const char *path) {
    FILE *f = fopen(path, "w");
    if (!f) return -1;
    size_t bytes = 0;
    for (int i = 0; i < n; i++) { fprintf(f, "%s\n", line[i]); bytes += strlen(line[i]) + 1; }
    if (fclose(f) == EOF) return -1;
    printf("wrote %d lines, %zu bytes to %s\n", n, bytes, path);
    dirty = 0;
    return 0;
}

/* line number: 1..n, '$' = n, '.' not supported; -1 if invalid */
static int num(const char *s, int max) {
    if (!s) return -1;
    if (!strcmp(s, "$")) return n;
    char *end;
    long v = strtol(s, &end, 10);
    if (*end || v < 1 || v > max) return -1;
    return (int)v;
}

static char *readline_stdin(const char *prompt) {
    static char *buf;
    static size_t bc;
    if (prompt && isatty(0)) { fputs(prompt, stdout); fflush(stdout); }
    ssize_t k = getline(&buf, &bc, stdin);
    if (k < 0) return 0;
    if (k && buf[k - 1] == '\n') buf[k - 1] = 0;
    return buf;
}

static void input(int at) {
    for (;;) {
        char prompt[24];
        snprintf(prompt, sizeof prompt, "%5d* ", at + 1);
        char *s = readline_stdin(prompt);
        if (!s || !strcmp(s, ".")) break;
        insert(at++, s);
    }
}

static void help(void) {
    puts("edit commands (N, M are line numbers; '$' is the last line):\n"
         "  p [N [M]]   print lines (all by default)   a        append lines at the end\n"
         "  i N         insert lines before line N     r N      replace line N\n"
         "  d N [M]     delete line N (or N..M)        / TEXT   list lines containing TEXT\n"
         "  s N OLD NEW replace the first OLD by NEW in line N\n"
         "  w           save    wq  save and quit    q  quit    q!  quit without saving\n"
         "Text input ends with a line holding only '.'.");
}

int main(int argc, char **argv) {
    if (argc != 2) { fprintf(stderr, "usage: edit FILE\n"); return 1; }
    const char *path = argv[1];
    int r = load(path);
    if (r < 0) err(1, "%s", path);
    printf("editing %s: %s%d lines. Type 'h' for help, 'p' to print, 'q' to quit.\n", path, r == 1 ? "new file, " : "", n);
    for (;;) {
        char *cmdline = readline_stdin("edit> ");
        if (!cmdline) {
            /* End of input never writes the file: it may be a closed pipe or a crashed
             * session, not a decision. Say so and fail, so that scripts notice. */
            if (dirty) { fprintf(stderr, "edit: end of input with unsaved changes; %s not saved\n", path); return 1; }
            break;
        }
        char *save_p, *cmd = strtok_r(cmdline, " \t", &save_p);
        if (!cmd) continue;
        char *a1 = strtok_r(0, " \t", &save_p);
        if (!strcmp(cmd, "h") || !strcmp(cmd, "?") || !strcmp(cmd, "help")) help();
        else if (!strcmp(cmd, "p") || !strcmp(cmd, "l")) {
            char *a2 = strtok_r(0, " \t", &save_p);
            if (!n) { puts("(empty)"); continue; }
            int from = a1 ? num(a1, n) : 1, to = a2 ? num(a2, n) : a1 ? from : n;
            if (from < 1 || to < from) { fprintf(stderr, "edit: lines must be within 1..%d\n", n); continue; }
            for (int i = from; i <= to; i++) printf("%5d  %s\n", i, line[i - 1]);
        } else if (!strcmp(cmd, "a")) input(n);
        else if (!strcmp(cmd, "i")) {
            int at = num(a1, n + 1);
            if (at < 1) { fprintf(stderr, "edit: usage: i N (1..%d)\n", n + 1); continue; }
            input(at - 1);
        } else if (!strcmp(cmd, "d")) {
            char *a2 = strtok_r(0, " \t", &save_p);
            int from = num(a1, n), to = a2 ? num(a2, n) : from;
            if (from < 1 || to < from) { fprintf(stderr, "edit: usage: d N [M] (1..%d)\n", n); continue; }
            for (int i = to; i >= from; i--) delete(i - 1);
            printf("deleted %d line%s\n", to - from + 1, to == from ? "" : "s");
        } else if (!strcmp(cmd, "r")) {
            int at = num(a1, n);
            if (at < 1) { fprintf(stderr, "edit: usage: r N (1..%d)\n", n); continue; }
            printf("%5d  %s\n", at, line[at - 1]);
            char prompt[24];
            snprintf(prompt, sizeof prompt, "%5d* ", at);
            char *s = readline_stdin(prompt);
            if (!s) continue;
            char *copy = xstrdup(s);
            delete(at - 1);
            insert(at - 1, copy);
            free(copy);
        } else if (!strcmp(cmd, "s")) {
            int at = num(a1, n);
            char *old = strtok_r(0, " \t", &save_p), *new = strtok_r(0, "", &save_p);
            if (at < 1 || !old) { fprintf(stderr, "edit: usage: s N OLD NEW\n"); continue; }
            if (!new) new = "";
            char *p = strstr(line[at - 1], old);
            if (!p) { fprintf(stderr, "edit: '%s' not found in line %d\n", old, at); continue; }
            size_t pre = (size_t)(p - line[at - 1]);
            char *nl = xmalloc(strlen(line[at - 1]) - strlen(old) + strlen(new) + 1);
            memcpy(nl, line[at - 1], pre);
            strcpy(nl + pre, new);
            strcat(nl, p + strlen(old));
            free(line[at - 1]);
            line[at - 1] = nl;
            dirty = 1;
            printf("%5d  %s\n", at, nl);
        } else if (!strcmp(cmd, "/")) {
            const char *rest = a1 ? a1 : "";
            char *more = strtok_r(0, "", &save_p);
            char pat[512];
            snprintf(pat, sizeof pat, "%s%s%s", rest, more ? " " : "", more ? more : "");
            for (int i = 0; i < n; i++) if (strstr(line[i], pat)) printf("%5d  %s\n", i + 1, line[i]);
        } else if (!strcmp(cmd, "w") || !strcmp(cmd, "wq")) {
            if (save(path) < 0) { warn("%s", path); continue; }
            if (!strcmp(cmd, "wq")) break;
        } else if (!strcmp(cmd, "q")) {
            if (dirty) { fprintf(stderr, "edit: unsaved changes: 'w' to save, 'q!' to discard\n"); continue; }
            break;
        } else if (!strcmp(cmd, "q!")) break;
        else fprintf(stderr, "edit: unknown command '%s' (h for help)\n", cmd);
    }
    return 0;
}
