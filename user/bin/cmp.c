/* cmp - compare two files byte by byte.   cmp [-s] FILE1 FILE2   ("-" = stdin)
 * Prints the first difference ("a b differ: byte N, line M"); exit 0 same, 1 differ,
 * 2 trouble. -s prints nothing. */
#include <stdio.h>
#include <string.h>
#include <err.h>

int main(int argc, char **argv) {
    int silent = 0, i = 1;
    if (i < argc && (!strcmp(argv[i], "-s") || !strcmp(argv[i], "--quiet"))) { silent = 1; i++; }
    if (argc - i != 2) { fprintf(stderr, "usage: cmp [-s] FILE1 FILE2\n"); return 2; }
    FILE *a = strcmp(argv[i], "-") ? fopen(argv[i], "r") : stdin;
    if (!a) { if (!silent) warn("%s", argv[i]); return 2; }
    FILE *b = strcmp(argv[i + 1], "-") ? fopen(argv[i + 1], "r") : stdin;
    if (!b) { if (!silent) warn("%s", argv[i + 1]); return 2; }
    long long byte = 1, line = 1;
    for (;;) {
        int x = getc(a), y = getc(b);
        if (x == EOF && y == EOF) return 0;
        if (x == EOF || y == EOF) {
            if (!silent) fprintf(stderr, "cmp: EOF on %s after byte %lld, line %lld\n", x == EOF ? argv[i] : argv[i + 1], byte - 1, line);
            return 1;
        }
        if (x != y) {
            if (!silent) printf("%s %s differ: byte %lld, line %lld\n", argv[i], argv[i + 1], byte, line);
            return 1;
        }
        if (x == '\n') line++;
        byte++;
    }
}
