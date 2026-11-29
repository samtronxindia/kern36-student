/* cut - select parts of lines.   cut -f LIST [-d DELIM] [-s] | -c LIST | -b LIST  [FILE...]
 * LIST: N, N-, N-M, -M, separated by commas (1-based). -f selects DELIM-separated fields
 * (default TAB); lines without the delimiter are printed whole unless -s. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <err.h>
#include "util.h"

struct range { long lo, hi; };   /* hi = -1: to the end */
static struct range *ranges;
static int nranges;

static int selected(long i) {
    for (int k = 0; k < nranges; k++)
        if (i >= ranges[k].lo && (ranges[k].hi < 0 || i <= ranges[k].hi)) return 1;
    return 0;
}

static void parse_list(const char *s) {
    char *copy = xstrdup(s), *save, *tok;
    for (tok = strtok_r(copy, ",", &save); tok; tok = strtok_r(0, ",", &save)) {
        struct range r;
        char *dash = strchr(tok, '-'), *end;
        if (!dash) {
            r.lo = r.hi = strtol(tok, &end, 10);
            if (*end || r.lo < 1) errx(1, "invalid field value '%s'", tok);
        } else {
            r.lo = dash == tok ? 1 : strtol(tok, &end, 10);
            if (dash != tok && (end != dash || r.lo < 1)) errx(1, "invalid range '%s'", tok);
            r.hi = dash[1] ? strtol(dash + 1, &end, 10) : -1;
            if (dash[1] && (*end || r.hi < 1)) errx(1, "invalid range '%s'", tok);
            if (r.hi >= 0 && r.hi < r.lo) errx(1, "invalid decreasing range");
        }
        ranges = xrealloc(ranges, sizeof *ranges * (size_t)(nranges + 1));
        ranges[nranges++] = r;
    }
    free(copy);
    if (!nranges) errx(1, "missing list of fields");
}

int main(int argc, char **argv) {
    int c, mode = 0, only_delim = 0;
    char delim = '\t';
    while ((c = getopt(argc, argv, "f:c:b:d:sn")) != -1) {
        switch (c) {
        case 'f': case 'c': case 'b':
            if (mode) errx(1, "only one type of list may be specified");
            mode = c == 'b' ? 'c' : c;
            parse_list(optarg);
            break;
        case 'd':
            if (strlen(optarg) != 1) errx(1, "the delimiter must be a single character");
            delim = optarg[0];
            break;
        case 's': only_delim = 1; break;
        case 'n': break;
        default: fprintf(stderr, "usage: cut -f LIST [-d DELIM] [-s] | -c LIST [FILE...]\n"); return 1;
        }
    }
    if (!mode) { warnx("you must specify a list of bytes, characters, or fields"); return 1; }
    char *dash[] = { "-", 0 };
    char **files = optind < argc ? argv + optind : dash;
    int status = 0;
    char *line = 0;
    size_t cap = 0;
    for (; *files; files++) {
        FILE *f = strcmp(*files, "-") ? fopen(*files, "r") : stdin;
        if (!f) { warn("%s", *files); status = 1; continue; }
        ssize_t n;
        while ((n = getline(&line, &cap, f)) >= 0) {
            size_t len = (size_t)n;
            int nl = len && line[len - 1] == '\n';
            if (nl) len--;
            if (mode == 'c') {
                for (size_t i = 0; i < len; i++) if (selected((long)i + 1)) putchar(line[i]);
            } else {
                if (!memchr(line, delim, len)) {
                    if (!only_delim) fwrite(line, 1, len, stdout);
                    else continue;
                } else {
                    long field = 1;
                    int first = 1;
                    size_t start = 0;
                    for (size_t i = 0; i <= len; i++) {
                        if (i < len && line[i] != delim) continue;
                        if (selected(field)) {
                            if (!first) putchar(delim);
                            fwrite(line + start, 1, i - start, stdout);
                            first = 0;
                        }
                        field++;
                        start = i + 1;
                    }
                }
            }
            putchar('\n');
        }
        if (f != stdin) fclose(f);
    }
    free(line);
    return fflush(stdout) == 0 ? status : 1;
}
