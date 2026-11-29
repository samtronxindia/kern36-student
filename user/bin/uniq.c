/* uniq - report or omit repeated adjacent lines.   uniq [-c] [-d] [-u] [-i] [INPUT [OUTPUT]]
 * -c prefixes each line with its count, -d prints only repeated lines, -u only unique
 * ones, -i ignores case. Input is usually sorted first (sort | uniq -c). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <strings.h>
#include <err.h>
#include "util.h"

int main(int argc, char **argv) {
    int c, count = 0, dups = 0, uniq = 0, icase = 0;
    while ((c = getopt(argc, argv, "cdui")) != -1) {
        switch (c) {
        case 'c': count = 1; break;
        case 'd': dups = 1; break;
        case 'u': uniq = 1; break;
        case 'i': icase = 1; break;
        default: fprintf(stderr, "usage: uniq [-cdui] [INPUT [OUTPUT]]\n"); return 1;
        }
    }
    FILE *in = stdin;
    if (optind < argc && strcmp(argv[optind], "-")) {
        in = fopen(argv[optind], "r");
        if (!in) err(1, "%s", argv[optind]);
    }
    if (optind + 1 < argc && !freopen(argv[optind + 1], "w", stdout)) err(1, "%s", argv[optind + 1]);
    char *prev = 0, *line = 0;
    size_t pcap = 0, cap = 0, plen = 0;
    ssize_t n;
    long long run = 0;
    for (;;) {
        n = getline(&line, &cap, in);
        size_t len = 0;
        if (n >= 0) { len = (size_t)n; if (len && line[len - 1] == '\n') len--; }
        int same = n >= 0 && run > 0 && len == plen &&
                   (icase ? !strncasecmp(line, prev, len) : !memcmp(line, prev, len));
        if (same) { run++; continue; }
        if (run > 0 && !((dups && run == 1) || (uniq && run > 1))) {
            if (count) printf("%7lld ", run);
            fwrite(prev, 1, plen, stdout);
            putchar('\n');
        }
        if (n < 0) break;
        if (len + 1 > pcap) { pcap = len + 64; prev = xrealloc(prev, pcap); }
        memcpy(prev, line, len);
        plen = len;
        run = 1;
    }
    if (ferror(in)) err(1, "read error");
    free(prev);
    free(line);
    return fflush(stdout) == 0 ? 0 : 1;
}
