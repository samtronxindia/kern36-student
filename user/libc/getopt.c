/* getopt.c - POSIX getopt and a small getopt_long.
 * Options may be grouped (-al), arguments attached (-n5) or separate (-n 5); "--" ends
 * the options; the first non-option argument ends them too (POSIX behaviour, no
 * permutation). A leading ':' in spec makes a missing argument return ':' silently. */
#include <unistd.h>
#include <getopt.h>
#include <string.h>
#include <stdio.h>
#include "internal.h"

char *optarg;
int optind = 1, opterr = 1, optopt;
static int nextchar; /* position inside a group like -abc */

int getopt(int argc, char *const argv[], const char *spec) {
    if (optind == 0) { optind = 1; nextchar = 0; } /* glibc-style reset */
    optarg = 0;
    if (!nextchar) {
        if (optind >= argc || !argv[optind] || argv[optind][0] != '-' || !argv[optind][1]) return -1;
        if (!strcmp(argv[optind], "--")) { optind++; return -1; }
        nextchar = 1;
    }
    const char *arg = argv[optind];
    int c = (unsigned char)arg[nextchar++];
    const char *p = c != ':' ? strchr(spec + (*spec == ':' || *spec == '+'), c) : 0;
    int colon = *spec == ':' || (*spec == '+' && spec[1] == ':');
    if (!p) {
        optopt = c;
        if (opterr && !colon) fprintf(stderr, "%s: invalid option -- '%c'\n", __progname, c);
        if (!arg[nextchar]) { optind++; nextchar = 0; }
        return '?';
    }
    if (p[1] == ':') {
        if (arg[nextchar]) optarg = (char *)arg + nextchar;      /* -n5 */
        else if (p[2] != ':') {                                  /* -n 5 (unless optional) */
            if (optind + 1 >= argc) {
                optopt = c;
                optind++;
                nextchar = 0;
                if (colon) return ':';
                if (opterr) fprintf(stderr, "%s: option requires an argument -- '%c'\n", __progname, c);
                return '?';
            }
            optarg = argv[++optind];
        }
        optind++;
        nextchar = 0;
        return c;
    }
    if (!arg[nextchar]) { optind++; nextchar = 0; }
    return c;
}

int getopt_long(int argc, char *const argv[], const char *spec, const struct option *lo, int *idx) {
    if (optind == 0) { optind = 1; nextchar = 0; }
    if (!nextchar && optind < argc && argv[optind] && !strncmp(argv[optind], "--", 2) && argv[optind][2]) {
        const char *name = argv[optind] + 2, *eq = strchr(name, '=');
        size_t nl = eq ? (size_t)(eq - name) : strlen(name);
        const struct option *match = 0;
        int ambiguous = 0;
        for (const struct option *o = lo; o && o->name; o++) {
            if (strncmp(o->name, name, nl)) continue;
            if (strlen(o->name) == nl) { match = o; ambiguous = 0; break; }
            if (match) ambiguous = 1;
            else match = o;
        }
        optind++;
        if (!match || ambiguous) {
            if (opterr) fprintf(stderr, "%s: %s option '--%.*s'\n", __progname, ambiguous ? "ambiguous" : "unrecognized", (int)nl, name);
            optopt = 0;
            return '?';
        }
        if (idx) *idx = (int)(match - lo);
        optarg = 0;
        if (match->has_arg == no_argument && eq) {
            if (opterr) fprintf(stderr, "%s: option '--%s' doesn't allow an argument\n", __progname, match->name);
            return '?';
        }
        if (match->has_arg != no_argument) {
            if (eq) optarg = (char *)eq + 1;
            else if (match->has_arg == required_argument) {
                if (optind >= argc) {
                    if (opterr) fprintf(stderr, "%s: option '--%s' requires an argument\n", __progname, match->name);
                    return *spec == ':' ? ':' : '?';
                }
                optarg = argv[optind++];
            }
        }
        if (match->flag) { *match->flag = match->val; return 0; }
        return match->val;
    }
    return getopt(argc, argv, spec);
}
