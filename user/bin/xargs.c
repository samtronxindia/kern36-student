/* xargs - build command lines from standard input.
 *   xargs [-0] [-n MAX] [-I REPLACE] [-t] [-r] [-d DELIM] [COMMAND [ARG...]]
 * Words are separated by blanks and newlines; quotes ('...', "...") and backslashes
 * group them, like GNU xargs. -0 / -d use a single delimiter character instead. -n puts
 * at most MAX words on each command line, -I runs the command once per input line with
 * REPLACE substituted, -t prints each command before running it, -r does not run the
 * command when there is no input. Exit status 123 if a command failed, 127 if it could
 * not be found. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <err.h>
#include <sys/wait.h>
#include "util.h"

static int trace, status;

static void run(char **argv) {
    if (trace) {
        for (int i = 0; argv[i]; i++) fprintf(stderr, "%s%s", i ? " " : "", argv[i]);
        fputc('\n', stderr);
    }
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) err(1, "fork");
    if (pid == 0) {
        execvp(argv[0], argv);
        int e = errno;
        warn("%s", argv[0]);
        _exit(e == ENOENT ? 127 : 126);
    }
    int st;
    while (waitpid(pid, &st, 0) < 0) if (errno != EINTR) err(1, "waitpid");
    if (WIFEXITED(st)) {
        int c = WEXITSTATUS(st);
        if (c == 255) { warnx("%s: exited with status 255; aborting", argv[0]); exit(124); }
        if (c == 127 || c == 126) exit(c);
        if (c) status = 123;
    } else {
        warnx("%s: terminated by signal %d", argv[0], WTERMSIG(st));
        exit(125);
    }
}

/* Read the next word; returns NULL at end of input. */
static char *next_word(int delim) {
    struct { char *s; size_t n, cap; } b = { 0, 0, 0 };
    int c, quote = 0, got = 0;
#define PUT(ch) do { if (b.n + 2 > b.cap) { b.cap = b.cap ? b.cap * 2 : 64; b.s = xrealloc(b.s, b.cap); } b.s[b.n++] = (char)(ch); got = 1; } while (0)
    if (delim >= 0) {
        while ((c = getchar()) != EOF && c != delim) PUT(c);
        if (c == EOF && !got) { free(b.s); return 0; }
        PUT(0);
        return b.s;
    }
    while ((c = getchar()) != EOF) {
        if (quote) {
            if (c == quote) { quote = 0; continue; }
            if (c == '\n') errx(1, "unmatched %s quote", quote == '"' ? "double" : "single");
            PUT(c);
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\n') { if (got) break; continue; }
        if (c == '\'' || c == '"') {
            quote = c;
            if (!b.s) { PUT(0); b.n = 0; }   /* '' is an empty word */
            got = 1;
            continue;
        }
        if (c == '\\') { c = getchar(); if (c == EOF) break; }
        PUT(c);
    }
    if (quote) errx(1, "unmatched %s quote", quote == '"' ? "double" : "single");
    if (!got) { free(b.s); return 0; }
    PUT(0);
    return b.s;
#undef PUT
}

int main(int argc, char **argv) {
    int c, maxn = 0, noempty = 0, delim = -1;
    const char *repl = 0;
    while ((c = getopt(argc, argv, "+0n:I:trd:L:")) != -1) {
        switch (c) {
        case '0': delim = 0; break;
        case 'd': delim = optarg[0] == '\\' && optarg[1] == 'n' ? '\n' : (unsigned char)optarg[0]; break;
        case 'n': case 'L': maxn = atoi(optarg); if (maxn < 1) errx(1, "invalid number '%s'", optarg); break;
        case 'I': repl = optarg; delim = '\n'; maxn = 1; break;
        case 't': trace = 1; break;
        case 'r': noempty = 1; break;
        default: fprintf(stderr, "usage: xargs [-0tr] [-n MAX] [-I REPL] [-d DELIM] [COMMAND [ARG...]]\n"); return 1;
        }
    }
    char *echo_cmd[] = { "echo", 0 };
    char **base = optind < argc ? argv + optind : echo_cmd;
    int nbase = optind < argc ? argc - optind : 1;
    const size_t limit = 100 * 1024;      /* bytes of arguments per command line */
    char **cmd = xmalloc(sizeof *cmd * (size_t)(nbase + 1));
    int ran = 0;
    for (;;) {
        int n = 0;
        size_t bytes = 0;
        for (int i = 0; i < nbase; i++) { bytes += strlen(base[i]) + 1; }
        char *w;
        char **words = 0;
        int nw = 0;
        while ((!maxn || nw < maxn) && bytes < limit && (w = next_word(delim))) {
            words = xrealloc(words, sizeof *words * (size_t)(nw + 1));
            words[nw++] = w;
            bytes += strlen(w) + 1;
        }
        if (!nw && (ran || noempty || repl)) { free(words); break; }
        if (repl) {
            /* -I: substitute in every argument */
            char **a = xmalloc(sizeof *a * (size_t)(nbase + 1));
            for (int i = 0; i < nbase; i++) {
                const char *s = base[i];
                size_t rl = strlen(repl);
                struct { char *p; size_t n, cap; } o = { 0, 0, 0 };
                o.cap = strlen(s) + 1;
                for (const char *q = strstr(s, repl); q && rl; q = strstr(q + rl, repl)) o.cap += strlen(words[0]);
                o.p = xmalloc(o.cap);
                while (*s) {
                    if (rl && !strncmp(s, repl, rl)) { strcpy(o.p + o.n, words[0]); o.n += strlen(words[0]); s += rl; }
                    else o.p[o.n++] = *s++;
                }
                o.p[o.n] = 0;
                a[i] = o.p;
            }
            a[nbase] = 0;
            run(a);
            for (int i = 0; i < nbase; i++) free(a[i]);
            free(a);
        } else {
            cmd = xrealloc(cmd, sizeof *cmd * (size_t)(nbase + nw + 1));
            for (int i = 0; i < nbase; i++) cmd[n++] = base[i];
            for (int i = 0; i < nw; i++) cmd[n++] = words[i];
            cmd[n] = 0;
            run(cmd);
        }
        ran = 1;
        for (int i = 0; i < nw; i++) free(words[i]);
        free(words);
        if (!nw) break;
    }
    free(cmd);
    return status;
}
