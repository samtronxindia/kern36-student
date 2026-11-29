/* sleep - pause.   sleep NUMBER[SUFFIX]...   SUFFIX: s (default), m, h, d.
 * NUMBER may have a fraction (sleep 0.5); several arguments are added up. */
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <errno.h>
#include <time.h>
#include <err.h>

int main(int argc, char **argv) {
    if (argc < 2) { warnx("missing operand"); return 1; }
    long long total_ns = 0;
    for (int i = 1; i < argc; i++) {
        const char *s = argv[i];
        long long whole = 0, frac = 0, fscale = 1;
        int any = 0;
        for (; isdigit((unsigned char)*s); s++) { whole = whole * 10 + (*s - '0'); any = 1; }
        if (*s == '.') for (s++; isdigit((unsigned char)*s); s++) { if (fscale < 1000000000) { frac = frac * 10 + (*s - '0'); fscale *= 10; } any = 1; }
        long long mul = 1;
        if (*s == 's') s++;
        else if (*s == 'm') { mul = 60; s++; }
        else if (*s == 'h') { mul = 3600; s++; }
        else if (*s == 'd') { mul = 86400; s++; }
        if (*s || !any) errx(1, "invalid time interval '%s'", argv[i]);
        total_ns += (whole * 1000000000LL + frac * (1000000000LL / fscale)) * mul;
    }
    struct timespec req = { total_ns / 1000000000LL, total_ns % 1000000000LL }, rem;
    while (nanosleep(&req, &rem) < 0) {
        if (errno != EINTR) err(1, "nanosleep");
        req = rem;
    }
    return 0;
}
