/* grep - print lines that match a pattern.
 *   grep [-EFGivwxcnlLhHoqsrR] [--color[=WHEN]] [-e PATTERN]... [-f FILE] PATTERN [FILE...]
 * -E extended regular expressions, -F fixed strings, -i ignore case, -v invert, -w whole
 * words, -x whole lines, -c count, -n line numbers, -l/-L files with/without matches,
 * -h/-H omit/show file names, -o only the matching parts, -q quiet, -s no messages about
 * unreadable files, -r/-R search directories recursively (-R follows symbolic links).
 * Exit status: 0 if a line was selected, 1 if none, 2 on an error.
 * The regular expression engine is lib/regex.c (no backtracking, no back-references). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <unistd.h>
#include <dirent.h>
#include <getopt.h>
#include <err.h>
#include <sys/stat.h>
#include "util.h"
#include "regex.h"

static int opt_E, opt_F, opt_i, opt_v, opt_w, opt_x, opt_c, opt_n, opt_l, opt_L, opt_o, opt_q, opt_s,
           opt_r, opt_R, opt_color;
static int show_names = -1;
static int status = 1;   /* 1 until something matches */
static int had_error;

static char **patterns;
static int npatterns;
static struct re **res;

static void add_pattern(const char *p) {
    /* a pattern containing newlines is several patterns */
    const char *s = p;
    for (;;) {
        const char *e = strchr(s, '\n');
        size_t n = e ? (size_t)(e - s) : strlen(s);
        patterns = xrealloc(patterns, sizeof *patterns * (size_t)(npatterns + 1));
        char *q = xmalloc(n + 1);
        memcpy(q, s, n);
        q[n] = 0;
        patterns[npatterns++] = q;
        if (!e) break;
        s = e + 1;
    }
}

static int word_char(int c) { return isalnum(c) || c == '_'; }

/* Fixed-string search (optionally case-insensitive) from position `from`. */
static int fixed_search(const char *pat, const char *s, size_t len, size_t from, size_t *ms, size_t *me) {
    size_t pl = strlen(pat);
    if (pl > len) return 0;
    for (size_t i = from; i + pl <= len; i++) {
        size_t k = 0;
        if (opt_i) { while (k < pl && tolower((unsigned char)s[i + k]) == tolower((unsigned char)pat[k])) k++; }
        else { while (k < pl && s[i + k] == pat[k]) k++; }
        if (k == pl) { *ms = i; *me = i + pl; return 1; }
    }
    return 0;
}

/* Find the next match of pattern k at or after `from` that satisfies -w/-x. */
static int find(int k, const char *s, size_t len, size_t from, size_t *ms, size_t *me) {
    for (size_t pos = from; pos <= len; ) {
        size_t a, b;
        int got = opt_F ? fixed_search(patterns[k], s, len, pos, &a, &b) : re_search(res[k], s, len, pos, &a, &b);
        if (!got) return 0;
        if (opt_x) {
            if (a == 0) {
                /* need a match that spans the whole line: check all ends from start 0 */
                if (opt_F) { if (b == len) { *ms = 0; *me = len; return 1; } }
                else {
                    size_t ends[64];
                    int n = re_match_ends(res[k], s, len, 0, ends, 64);
                    for (int i = 0; i < n; i++) if (ends[i] == len) { *ms = 0; *me = len; return 1; }
                }
            }
            return 0;
        }
        if (opt_w) {
            int left_ok = a == 0 || !word_char((unsigned char)s[a - 1]);
            if (left_ok) {
                if (opt_F) {
                    if (b == len || !word_char((unsigned char)s[b])) { *ms = a; *me = b; return 1; }
                } else {
                    size_t ends[256];
                    int n = re_match_ends(res[k], s, len, a, ends, 256);
                    for (int i = 0; i < n; i++)
                        if (ends[i] > a && (ends[i] == len || !word_char((unsigned char)s[ends[i]]))) {
                            *ms = a; *me = ends[i]; return 1;
                        }
                }
            }
            pos = a + 1;
            continue;
        }
        *ms = a;
        *me = b;
        return 1;
    }
    return 0;
}

static int line_matches(const char *s, size_t len) {
    for (int k = 0; k < npatterns; k++) {
        if (!opt_F && !opt_w && !opt_x) {
            if (re_match_any(res[k], s, len)) return 1;
            continue;
        }
        size_t a, b;
        if (find(k, s, len, 0, &a, &b)) return 1;
    }
    return 0;
}

/* The earliest match of any pattern at or after `from` (for -o and colouring). */
static int next_match(const char *s, size_t len, size_t from, size_t *ms, size_t *me) {
    int found = 0;
    for (int k = 0; k < npatterns; k++) {
        size_t a, b;
        if (find(k, s, len, from, &a, &b) && (!found || a < *ms || (a == *ms && b > *me))) {
            *ms = a;
            *me = b;
            found = 1;
        }
    }
    return found;
}

static void prefix(const char *name, long long lineno, char sep) {
    if (show_names) {
        if (opt_color) printf("\x1b[35m%s\x1b[36m%c\x1b[0m", name, sep);
        else printf("%s%c", name, sep);
    }
    if (opt_n) {
        if (opt_color) printf("\x1b[32m%lld\x1b[36m%c\x1b[0m", lineno, sep);
        else printf("%lld%c", lineno, sep);
    }
}

static void grep_stream(FILE *f, const char *name) {
    char *line = 0;
    size_t cap = 0;
    ssize_t n;
    long long lineno = 0, count = 0;
    int binary = 0;
    while ((n = getline(&line, &cap, f)) >= 0) {
        lineno++;
        size_t len = (size_t)n;
        if (len && line[len - 1] == '\n') len--;
        if (!binary && memchr(line, 0, len)) binary = 1;
        int m = line_matches(line, len);
        if (m == opt_v) continue;
        count++;
        status = 0;
        if (opt_q) break;
        if (opt_l || opt_L) break;
        if (opt_c) continue;
        if (binary) {
            printf("Binary file %s matches\n", name);
            break;
        }
        if (opt_o) {
            if (opt_v) continue;
            size_t pos = 0, a, b;
            while (pos <= len && next_match(line, len, pos, &a, &b)) {
                if (b == a) { pos = a + 1; continue; }   /* empty matches are not printed */
                prefix(name, lineno, ':');
                if (opt_color) printf("\x1b[01;31m");
                fwrite(line + a, 1, b - a, stdout);
                if (opt_color) printf("\x1b[0m");
                putchar('\n');
                pos = b;
            }
            continue;
        }
        prefix(name, lineno, ':');
        if (opt_color && !opt_v) {
            size_t pos = 0, a, b;
            while (pos <= len && next_match(line, len, pos, &a, &b)) {
                if (b == a) { if (a >= len) break; fwrite(line + pos, 1, a + 1 - pos, stdout); pos = a + 1; continue; }
                fwrite(line + pos, 1, a - pos, stdout);
                printf("\x1b[01;31m");
                fwrite(line + a, 1, b - a, stdout);
                printf("\x1b[0m");
                pos = b;
            }
            if (pos < len) fwrite(line + pos, 1, len - pos, stdout);
        } else {
            fwrite(line, 1, len, stdout);
        }
        putchar('\n');
    }
    if (ferror(f)) {
        if (!opt_s) warn("%s", name);
        had_error = 1;
    }
    free(line);
    if (opt_c) {
        if (show_names) printf("%s:", name);
        printf("%lld\n", count);
    }
    if (opt_l && count) printf("%s\n", name);
    if (opt_L && !count) printf("%s\n", name);
}

static void grep_path(const char *path, int top);

static int cmp_names(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static void grep_dir(const char *path) {
    DIR *d = opendir(path);
    if (!d) { if (!opt_s) warn("%s", path); had_error = 1; return; }
    char **names = 0;
    size_t n = 0, cap = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (n == cap) { cap = cap ? cap * 2 : 32; names = xrealloc(names, cap * sizeof *names); }
        names[n++] = xstrdup(e->d_name);
    }
    closedir(d);
    qsort(names, n, sizeof *names, cmp_names);   /* deterministic order */
    for (size_t i = 0; i < n; i++) {
        char *p = strcmp(path, ".") ? path_join(path, names[i]) : xstrdup(names[i]);
        grep_path(p, 0);
        free(p);
        free(names[i]);
    }
    free(names);
}

static void grep_path(const char *path, int top) {
    if (!strcmp(path, "-")) { grep_stream(stdin, "(standard input)"); return; }
    struct stat st;
    int r = (opt_R || top) ? stat(path, &st) : lstat(path, &st);
    if (r < 0) { if (!opt_s) warn("%s", path); had_error = 1; return; }
    if (S_ISLNK(st.st_mode)) return;        /* -r: symbolic links inside trees are skipped */
    if (S_ISDIR(st.st_mode)) {
        if (opt_r || opt_R) grep_dir(path);
        else if (!opt_s) warnx("%s: Is a directory", path);
        return;
    }
    if (!top && !S_ISREG(st.st_mode)) return;   /* devices and fifos inside trees */
    FILE *f = fopen(path, "r");
    if (!f) { if (!opt_s) warn("%s", path); had_error = 1; return; }
    grep_stream(f, path);
    fclose(f);
}

static void usage(void) {
    fprintf(stderr, "usage: grep [-EFGivwxcnlLhHoqsrR] [-e PATTERN]... [-f FILE] [PATTERN] [FILE...]\n");
    exit(2);
}

int main(int argc, char **argv) {
    static struct option lo[] = { { "color", optional_argument, 0, 'C' }, { "colour", optional_argument, 0, 'C' },
                                  { "help", no_argument, 0, 'U' }, { 0, 0, 0, 0 } };
    int c, color = 0;
    while ((c = getopt_long(argc, argv, "EFGivwxcnlLhHoqsrRe:f:y", lo, 0)) != -1) {
        switch (c) {
        case 'E': opt_E = 1; opt_F = 0; break;
        case 'F': opt_F = 1; opt_E = 0; break;
        case 'G': opt_E = opt_F = 0; break;
        case 'i': case 'y': opt_i = 1; break;
        case 'v': opt_v = 1; break;
        case 'w': opt_w = 1; break;
        case 'x': opt_x = 1; break;
        case 'c': opt_c = 1; break;
        case 'n': opt_n = 1; break;
        case 'l': opt_l = 1; break;
        case 'L': opt_L = 1; break;
        case 'h': show_names = 0; break;
        case 'H': show_names = 1; break;
        case 'o': opt_o = 1; break;
        case 'q': opt_q = 1; break;
        case 's': opt_s = 1; break;
        case 'r': opt_r = 1; break;
        case 'R': opt_R = 1; break;
        case 'e': add_pattern(optarg); break;
        case 'f': {
            FILE *f = strcmp(optarg, "-") ? fopen(optarg, "r") : stdin;
            if (!f) { warn("%s", optarg); return 2; }
            char *line = 0;
            size_t cap = 0;
            ssize_t n;
            while ((n = getline(&line, &cap, f)) >= 0) {
                if (n && line[n - 1] == '\n') line[n - 1] = 0;
                add_pattern(line);
            }
            free(line);
            if (f != stdin) fclose(f);
            break;
        }
        case 'C':
            if (!optarg || !strcmp(optarg, "always")) color = 1;
            else if (!strcmp(optarg, "auto")) color = 2;
            else color = 0;
            break;
        case 'U':
            printf("usage: grep [-EFGivwxcnlLhHoqsrR] [-e PATTERN]... [-f FILE] [PATTERN] [FILE...]\n");
            return 0;
        default: usage();
        }
    }
    if (!npatterns) {
        if (optind >= argc) usage();
        add_pattern(argv[optind++]);
    }
    opt_color = color == 1 || (color == 2 && isatty(1));
    if (opt_c || opt_l || opt_L || opt_q) opt_color = 0;
    res = xmalloc(sizeof *res * (size_t)npatterns);
    for (int k = 0; k < npatterns && !opt_F; k++) {
        char errbuf[128];
        res[k] = re_compile(patterns[k], (opt_E ? RE_EXTENDED : 0) | (opt_i ? RE_ICASE : 0), errbuf, sizeof errbuf);
        if (!res[k]) errx(2, "%s: %s", patterns[k], errbuf);
    }
    int nfiles = argc - optind;
    if (show_names < 0) {
        /* file names are shown for several files, and for a recursive search of a directory */
        show_names = nfiles > 1;
        if ((opt_r || opt_R) && nfiles <= 1) {
            struct stat st;
            show_names = nfiles == 0 || (stat(argv[optind], &st) == 0 && S_ISDIR(st.st_mode));
        }
    }
    if (nfiles == 0) {
        if (opt_r || opt_R) grep_dir(".");
        else grep_stream(stdin, "(standard input)");
    }
    for (int i = optind; i < argc && !(opt_q && status == 0); i++) grep_path(argv[i], 1);
    fflush(stdout);
    if (opt_q && status == 0) return 0;
    return had_error ? 2 : status;
}
