/* tr - translate or delete characters.   tr [-c] [-d] [-s] SET1 [SET2]
 * SETs may contain ranges (a-z), escapes (\n \t \\ \NNN) and classes ([:upper:] [:lower:]
 * [:digit:] [:alpha:] [:alnum:] [:space:] [:blank:] [:punct:] [:print:] [:cntrl:]
 * [:xdigit:] [:graph:]). If SET2 is shorter than SET1 its last character is repeated.
 * -d deletes characters in SET1, -s squeezes runs of the same character (of the last
 * set given) into one, -c uses the complement of SET1. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <unistd.h>
#include <err.h>
#include "util.h"

/* Expand a set specification into a list of characters (in order). Returns the length.
 * upper/lower classes are remembered so [:lower:] -> [:upper:] maps case. */
static int expand(const char *s, unsigned char *out) {
    int n = 0;
    while (*s && n < 4096) {
        if (s[0] == '[' && s[1] == ':') {
            const char *e = strstr(s + 2, ":]");
            if (e) {
                size_t l = (size_t)(e - s - 2);
                static const struct { const char *name; int (*f)(int); } cl[] = {
                    { "upper", isupper }, { "lower", islower }, { "digit", isdigit }, { "alpha", isalpha },
                    { "alnum", isalnum }, { "space", isspace }, { "blank", isblank }, { "punct", ispunct },
                    { "print", isprint }, { "cntrl", iscntrl }, { "xdigit", isxdigit }, { "graph", isgraph }, { 0, 0 } };
                int k;
                for (k = 0; cl[k].name; k++) if (strlen(cl[k].name) == l && !strncmp(cl[k].name, s + 2, l)) break;
                if (!cl[k].name) errx(1, "invalid character class '%.*s'", (int)l, s + 2);
                for (int c = 0; c < 256; c++) if (cl[k].f(c) && n < 4096) out[n++] = (unsigned char)c;
                s = e + 2;
                continue;
            }
        }
        int c;
        if (*s == '\\' && s[1]) {
            s++;
            if (*s >= '0' && *s <= '7') {
                c = 0;
                for (int k = 0; k < 3 && *s >= '0' && *s <= '7'; k++) c = c * 8 + (*s++ - '0');
            } else {
                switch (*s) {
                case 'n': c = '\n'; break;
                case 't': c = '\t'; break;
                case 'r': c = '\r'; break;
                case 'a': c = '\a'; break;
                case 'b': c = '\b'; break;
                case 'f': c = '\f'; break;
                case 'v': c = '\v'; break;
                default: c = (unsigned char)*s; break;
                }
                s++;
            }
        } else {
            c = (unsigned char)*s++;
        }
        if (s[0] == '-' && s[1]) {
            s++;
            int hi;
            if (*s == '\\' && s[1]) { s++; hi = *s == 'n' ? '\n' : *s == 't' ? '\t' : (unsigned char)*s; s++; }
            else hi = (unsigned char)*s++;
            if (hi < c) errx(1, "range-endpoints of '%c-%c' are in reverse collating sequence order", c, hi);
            for (int x = c; x <= hi && n < 4096; x++) out[n++] = (unsigned char)x;
            continue;
        }
        out[n++] = (unsigned char)c;
    }
    return n;
}

int main(int argc, char **argv) {
    int c, del = 0, squeeze = 0, comp = 0;
    while ((c = getopt(argc, argv, "cdsC")) != -1) {
        switch (c) {
        case 'c': case 'C': comp = 1; break;
        case 'd': del = 1; break;
        case 's': squeeze = 1; break;
        default: fprintf(stderr, "usage: tr [-cds] SET1 [SET2]\n"); return 1;
        }
    }
    int nsets = argc - optind;
    if (nsets < 1 || nsets > 2 || (!del && !squeeze && nsets != 2) || (del && !squeeze && nsets != 1)) {
        warnx(nsets < 1 ? "missing operand" : nsets > 2 ? "extra operand" : "wrong number of sets");
        fprintf(stderr, "usage: tr [-cds] SET1 [SET2]\n");
        return 1;
    }
    static unsigned char s1[4096], s2[4096];
    int n1 = expand(argv[optind], s1);
    int n2 = nsets > 1 ? expand(argv[optind + 1], s2) : 0;
    unsigned char in1[256] = { 0 }, map[256], sq[256] = { 0 };
    for (int i = 0; i < n1; i++) in1[s1[i]] = 1;
    if (comp) {
        /* the complement, in ascending order */
        n1 = 0;
        for (int x = 0; x < 256; x++) if (!in1[x]) s1[n1++] = (unsigned char)x;
        memset(in1, 0, sizeof in1);
        for (int i = 0; i < n1; i++) in1[s1[i]] = 1;
    }
    for (int x = 0; x < 256; x++) map[x] = (unsigned char)x;
    int translate = !del && n2 > 0;
    if (translate) {
        for (int i = 0; i < n1; i++) map[s1[i]] = s2[i < n2 ? i : n2 - 1];
    }
    /* squeeze applies to SET2 when translating, else to SET1 */
    if (squeeze) {
        if (nsets == 2 && !del) for (int i = 0; i < n2; i++) sq[s2[i]] = 1;
        else if (nsets == 2) for (int i = 0; i < n2; i++) sq[s2[i]] = 1;
        else for (int i = 0; i < n1; i++) sq[s1[i]] = 1;
    }
    unsigned char buf[65536], out[65536];
    int last = -1;
    for (;;) {
        ssize_t n = read(0, buf, sizeof buf);
        if (n < 0) { if (errno == EINTR) continue; err(1, "read error"); }
        if (n == 0) break;
        size_t o = 0;
        for (ssize_t i = 0; i < n; i++) {
            unsigned char ch = buf[i];
            if (del && in1[ch]) continue;
            if (translate) ch = map[ch];
            if (squeeze && sq[ch] && last == ch) continue;
            out[o++] = ch;
            last = ch;
        }
        if (write_all(1, out, o) < 0) err(1, "write error");
    }
    return 0;
}
