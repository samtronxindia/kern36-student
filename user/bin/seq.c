/* seq - print a sequence of numbers.   seq [-s SEP] [-w] [FIRST [INCREMENT]] LAST
 * Decimal fractions are handled exactly (fixed point, no floating point): "seq 0 0.25 1"
 * prints 0.00 0.25 0.50 0.75 1.00, with as many decimals as the most precise argument,
 * like GNU seq. -w pads with leading zeros to equal width. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <err.h>

/* Parse a decimal number into an integer scaled by 10^decimals; returns -1 if invalid. */
static int parse(const char *s, long long *v, int *decimals) {
    int neg = 0, d = 0, any = 0;
    long long x = 0;
    if (*s == '-' || *s == '+') neg = *s++ == '-';
    for (; isdigit((unsigned char)*s); s++) { x = x * 10 + (*s - '0'); any = 1; }
    if (*s == '.') for (s++; isdigit((unsigned char)*s); s++) { x = x * 10 + (*s - '0'); d++; any = 1; }
    if (*s || !any || d > 9) return -1;
    *v = neg ? -x : x;
    *decimals = d;
    return 0;
}

static long long scale(long long v, int from, int to) {
    while (from++ < to) v *= 10;
    return v;
}

static void format(long long v, int decimals, int width, char *out, size_t cap) {
    long long p = 1;
    for (int i = 0; i < decimals; i++) p *= 10;
    int neg = v < 0;
    unsigned long long a = neg ? 0ULL - (unsigned long long)v : (unsigned long long)v;
    char body[64];
    if (decimals) snprintf(body, sizeof body, "%llu.%0*llu", a / (unsigned long long)p, decimals, a % (unsigned long long)p);
    else snprintf(body, sizeof body, "%llu", a);
    int len = (int)strlen(body) + neg;
    int pad = width > len ? width - len : 0;
    snprintf(out, cap, "%s%.*s%s", neg ? "-" : "", pad, "00000000000000000000000000000000", body);
}

int main(int argc, char **argv) {
    const char *sep = "\n";
    int equal = 0, i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1] && !isdigit((unsigned char)argv[i][1]) && argv[i][1] != '.'; i++) {
        if (!strcmp(argv[i], "-w")) equal = 1;
        else if (!strcmp(argv[i], "-s") && i + 1 < argc) sep = argv[++i];
        else if (!strncmp(argv[i], "-s", 2)) sep = argv[i] + 2;
        else if (!strcmp(argv[i], "--")) { i++; break; }
        else { fprintf(stderr, "usage: seq [-s SEP] [-w] [FIRST [INCREMENT]] LAST\n"); return 1; }
    }
    int n = argc - i;
    if (n < 1 || n > 3) { fprintf(stderr, "usage: seq [-s SEP] [-w] [FIRST [INCREMENT]] LAST\n"); return 1; }
    long long first = 1, inc = 1, last;
    int df = 0, di = 0, dl = 0;
    if (parse(argv[argc - 1], &last, &dl) < 0) errx(1, "invalid floating point argument: '%s'", argv[argc - 1]);
    if (n >= 2 && parse(argv[i], &first, &df) < 0) errx(1, "invalid floating point argument: '%s'", argv[i]);
    if (n == 3 && parse(argv[i + 1], &inc, &di) < 0) errx(1, "invalid floating point argument: '%s'", argv[i + 1]);
    if (inc == 0) errx(1, "invalid Zero increment value: '%s'", argv[i + 1]);
    int d = df > di ? df : di;   /* GNU: precision of FIRST and INCREMENT */
    int dall = d > dl ? d : dl;
    first = scale(first, df, dall);
    inc = scale(inc, di, dall);
    last = scale(last, dl, dall);
    int width = 0;
    if (equal) {
        char a[64], b[64];
        format(first, d, 0, a, sizeof a);
        long long lastv = first + (last - first) / inc * inc;
        format(lastv, d, 0, b, sizeof b);
        width = (int)(strlen(a) > strlen(b) ? strlen(a) : strlen(b));
    }
    long long p = 1;
    for (int k = d; k < dall; k++) p *= 10;
    int firstout = 1;
    for (long long v = first; inc > 0 ? v <= last : v >= last; v += inc) {
        char buf[80];
        format(v / p, d, width, buf, sizeof buf);
        if (!firstout) fputs(sep, stdout);
        fputs(buf, stdout);
        firstout = 0;
    }
    if (!firstout) putchar('\n');
    return fflush(stdout) == 0 ? 0 : 1;
}
