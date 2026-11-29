/* sort - sort lines of text.
 *   sort [-r] [-n] [-u] [-f] [-b] [-s] [-c] [-t SEP] [-k POS1[,POS2]]... [-o FILE] [FILE...]
 * Compares whole lines byte by byte ("C" locale) unless keys are given. -n compares
 * leading numbers (with sign and decimals), -f folds case, -b ignores leading blanks in
 * keys, -r reverses, -u keeps the first of each run of equal lines, -s keeps equal lines
 * in input order (otherwise ties are broken by comparing whole lines, as GNU sort does).
 * -k F[.C][OPTS][,F[.C][OPTS]]: fields are numbered from 1; without -t a field starts at
 * a blank-to-non-blank transition and includes its leading blanks. OPTS: b f n r.
 * Merge sort (stable), all input held in memory. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <err.h>
#include "util.h"

struct key { int f1, c1, f2, c2; int numeric, reverse, fold, blank; int has_opts; };
static struct key keys[16];
static int nkeys;
static int g_numeric, g_reverse, g_unique, g_fold, g_blank, g_stable, g_check;
static int sep = -1;   /* -t character, -1 = blank-separated */

struct line { const char *s; size_t len; };

/* Locate field f (1-based) start in s; with -t, fields are separated by the character. */
static size_t field_start(const char *s, size_t len, int f) {
    size_t i = 0;
    if (sep >= 0) {
        for (int k = 1; k < f; k++) {
            const char *q = memchr(s + i, sep, len - i);
            if (!q) return len;
            i = (size_t)(q - s) + 1;
        }
        return i;
    }
    for (int k = 1; k < f; k++) {
        while (i < len && isblank((unsigned char)s[i])) i++;
        while (i < len && !isblank((unsigned char)s[i])) i++;
    }
    return i;
}

static size_t field_end(const char *s, size_t len, int f) {
    size_t i = field_start(s, len, f);
    if (sep >= 0) {
        const char *q = memchr(s + i, sep, len - i);
        return q ? (size_t)(q - s) : len;
    }
    while (i < len && isblank((unsigned char)s[i])) i++;
    while (i < len && !isblank((unsigned char)s[i])) i++;
    return i;
}

static void key_span(const struct key *k, const char *s, size_t len, size_t *a, size_t *b) {
    size_t st = field_start(s, len, k->f1);
    if (k->blank || g_blank) while (st < len && isblank((unsigned char)s[st])) st++;
    if (k->c1 > 1) st += (size_t)(k->c1 - 1);
    if (st > len) st = len;
    size_t en;
    if (k->f2 == 0) en = len;
    else if (k->c2 == 0) en = field_end(s, len, k->f2);
    else {
        en = field_start(s, len, k->f2);
        if (k->blank || g_blank) while (en < len && isblank((unsigned char)s[en])) en++;
        en += (size_t)k->c2;
        if (en > len) en = len;
    }
    if (en < st) en = st;
    *a = st;
    *b = en;
}

/* Numeric value comparison of the leading number in two strings, without floating point:
 * compare sign, then integer digits (by length, then lexically), then fraction digits. */
static int num_cmp(const char *a, size_t al, const char *b, size_t bl) {
    size_t i = 0, j = 0;
    while (i < al && isblank((unsigned char)a[i])) i++;
    while (j < bl && isblank((unsigned char)b[j])) j++;
    int na = i < al && a[i] == '-', nb = j < bl && b[j] == '-';
    if (na) i++;
    if (nb) j++;
    size_t ia = i, ja = j;
    while (i < al && isdigit((unsigned char)a[i])) i++;
    while (j < bl && isdigit((unsigned char)b[j])) j++;
    /* skip leading zeros */
    while (ia < i && a[ia] == '0') ia++;
    while (ja < j && b[ja] == '0') ja++;
    size_t fa = i, fb = j, fae = i, fbe = j;
    if (fa < al && a[fa] == '.') { fa++; fae = fa; while (fae < al && isdigit((unsigned char)a[fae])) fae++; }
    else fa = fae;
    if (fb < bl && b[fb] == '.') { fb++; fbe = fb; while (fbe < bl && isdigit((unsigned char)b[fbe])) fbe++; }
    else fb = fbe;
    /* is either value zero? (-0 == 0) */
    int za = i == ia, zb = j == ja;
    for (size_t k = fa; k < fae && za; k++) if (a[k] != '0') za = 0;
    for (size_t k = fb; k < fbe && zb; k++) if (b[k] != '0') zb = 0;
    if (za) na = 0;
    if (zb) nb = 0;
    if (na != nb) return na ? -1 : 1;
    int r;
    size_t la = i - ia, lb = j - ja;
    if (la != lb) r = la < lb ? -1 : 1;
    else {
        r = memcmp(a + ia, b + ja, la);
        if (!r) {
            size_t k = 0;
            for (;; k++) {
                int ca = fa + k < fae ? a[fa + k] : '0', cb = fb + k < fbe ? b[fb + k] : '0';
                if (fa + k >= fae && fb + k >= fbe) break;
                if (ca != cb) { r = ca < cb ? -1 : 1; break; }
            }
        }
        r = r < 0 ? -1 : r > 0;
    }
    return na ? -r : r;
}

static int text_cmp(const char *a, size_t al, const char *b, size_t bl, int fold) {
    size_t n = al < bl ? al : bl;
    for (size_t i = 0; i < n; i++) {
        int x = (unsigned char)a[i], y = (unsigned char)b[i];
        if (fold) { x = toupper(x); y = toupper(y); }
        if (x != y) return x < y ? -1 : 1;
    }
    return al == bl ? 0 : al < bl ? -1 : 1;
}

/* Compare by the keys only (0 = equal for -u). */
static int key_cmp(const struct line *x, const struct line *y) {
    if (!nkeys) {
        int r = g_numeric ? num_cmp(x->s, x->len, y->s, y->len) : text_cmp(x->s, x->len, y->s, y->len, g_fold);
        return g_reverse ? -r : r;
    }
    for (int i = 0; i < nkeys; i++) {
        const struct key *k = &keys[i];
        size_t a1, a2, b1, b2;
        key_span(k, x->s, x->len, &a1, &a2);
        key_span(k, y->s, y->len, &b1, &b2);
        int numeric = k->has_opts ? k->numeric : g_numeric;
        int fold = k->has_opts ? k->fold : g_fold;
        int rev = k->has_opts ? k->reverse : g_reverse;
        int r = numeric ? num_cmp(x->s + a1, a2 - a1, y->s + b1, b2 - b1)
                        : text_cmp(x->s + a1, a2 - a1, y->s + b1, b2 - b1, fold);
        if (r) return rev ? -r : r;
    }
    return 0;
}

static int full_cmp(const struct line *x, const struct line *y) {
    int r = key_cmp(x, y);
    if (r || g_stable || g_unique) return r;
    /* last resort: whole lines, byte order (reversed with -r) */
    r = text_cmp(x->s, x->len, y->s, y->len, 0);
    return g_reverse ? -r : r;
}

static void merge_sort(struct line *v, struct line *tmp, size_t n) {
    if (n < 2) return;
    size_t h = n / 2;
    merge_sort(v, tmp, h);
    merge_sort(v + h, tmp, n - h);
    if (full_cmp(&v[h - 1], &v[h]) <= 0) return;   /* already in order */
    size_t i = 0, j = h, k = 0;
    while (i < h && j < n) tmp[k++] = full_cmp(&v[j], &v[i]) < 0 ? v[j++] : v[i++];
    while (i < h) tmp[k++] = v[i++];
    while (j < n) tmp[k++] = v[j++];
    memcpy(v, tmp, n * sizeof *v);
}

static int parse_pos(const char *s, int *f, int *c, struct key *k, int end) {
    char *e;
    long v = strtol(s, &e, 10);
    if (e == s || v < (end ? 0 : 1)) return -1;
    *f = (int)v;
    *c = 0;
    if (*e == '.') {
        const char *q = e + 1;
        v = strtol(q, &e, 10);
        if (e == q || v < (end ? 0 : 1)) return -1;
        *c = (int)v;
    }
    for (; *e && *e != ','; e++) {
        k->has_opts = 1;
        switch (*e) {
        case 'n': k->numeric = 1; break;
        case 'r': k->reverse = 1; break;
        case 'f': k->fold = 1; break;
        case 'b': k->blank = 1; break;
        default: return -1;
        }
    }
    return (int)(e - s);
}

int main(int argc, char **argv) {
    int c;
    const char *outfile = 0;
    while ((c = getopt(argc, argv, "rnufbsct:k:o:gM")) != -1) {
        switch (c) {
        case 'r': g_reverse = 1; break;
        case 'n': case 'g': g_numeric = 1; break;
        case 'u': g_unique = 1; break;
        case 'f': g_fold = 1; break;
        case 'b': g_blank = 1; break;
        case 's': g_stable = 1; break;
        case 'c': g_check = 1; break;
        case 'M': break;
        case 'o': outfile = optarg; break;
        case 't':
            if (!optarg[0] || (optarg[1] && strcmp(optarg, "\\0"))) errx(2, "multi-character tab '%s'", optarg);
            sep = strcmp(optarg, "\\0") ? (unsigned char)optarg[0] : 0;
            break;
        case 'k': {
            if (nkeys == 16) errx(2, "too many keys");
            struct key *k = &keys[nkeys];
            memset(k, 0, sizeof *k);
            int n = parse_pos(optarg, &k->f1, &k->c1, k, 0);
            if (n < 0) errx(2, "invalid key '%s'", optarg);
            if (optarg[n] == ',') {
                if (parse_pos(optarg + n + 1, &k->f2, &k->c2, k, 1) < 0 || k->f2 == 0)
                    errx(2, "invalid key '%s'", optarg);
            }
            nkeys++;
            break;
        }
        default: fprintf(stderr, "usage: sort [-rnufbsc] [-t SEP] [-k KEY]... [-o FILE] [FILE...]\n"); return 2;
        }
    }
    /* read all input into one buffer, then index the lines */
    char *data = 0;
    size_t len = 0, cap = 0;
    char *dash[] = { "-", 0 };
    char **files = optind < argc ? argv + optind : dash;
    size_t nfiles = 0, *fend = xmalloc(sizeof *fend * (size_t)(argc + 1));   /* data offset where each file ends */
    char **fname = optind < argc ? argv + optind : dash;
    for (; *files; files++) {
        int fd = open_input(*files);
        if (fd < 0) return 2;
        char buf[65536];
        for (;;) {
            ssize_t n = read(fd, buf, sizeof buf);
            if (n < 0) { if (errno == EINTR) continue; err(2, "%s", *files); }
            if (n == 0) break;
            if (len + (size_t)n + 1 > cap) { cap = (len + (size_t)n + 1) * 2; data = xrealloc(data, cap); }
            memcpy(data + len, buf, (size_t)n);
            len += (size_t)n;
        }
        if (fd) close(fd);
        /* each file's last line ends here even without a newline */
        if (len && data[len - 1] != '\n') {
            if (len + 1 > cap) { cap = len * 2 + 2; data = xrealloc(data, cap); }
            data[len++] = '\n';
        }
        fend[nfiles++] = len;
    }
    size_t nlines = 0;
    for (size_t i = 0; i < len; i++) if (data[i] == '\n') nlines++;
    struct line *v = xmalloc(sizeof *v * (nlines ? nlines : 1));
    struct line *tmp = xmalloc(sizeof *tmp * (nlines ? nlines : 1));
    size_t k = 0, start = 0;
    for (size_t i = 0; i < len; i++)
        if (data[i] == '\n') { v[k].s = data + start; v[k].len = i - start; k++; start = i + 1; }
    if (g_check) {
        for (size_t i = 1; i < nlines; i++) {
            int r = full_cmp(&v[i - 1], &v[i]);
            if (r > 0 || (g_unique && r == 0)) {
                /* the file the line came from, and its number within that file */
                size_t f = 0, first = 0;
                while (f + 1 < nfiles && (size_t)(v[i].s - data) >= fend[f]) f++;
                if (f > 0) while (first < i && (size_t)(v[first].s - data) < fend[f - 1]) first++;
                fprintf(stderr, "sort: %s:%zu: disorder: %.*s\n", fname[f], i - first + 1, (int)v[i].len, v[i].s);
                return 1;
            }
        }
        return 0;
    }
    merge_sort(v, tmp, nlines);
    if (outfile) {
        int fd = open(outfile, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd < 0) err(2, "open failed: %s", outfile);
        if (dup2(fd, 1) < 0) err(2, "dup2");
        close(fd);
    }
    for (size_t i = 0; i < nlines; i++) {
        if (g_unique && i > 0 && key_cmp(&v[i - 1], &v[i]) == 0) continue;
        fwrite(v[i].s, 1, v[i].len, stdout);
        putchar('\n');
    }
    if (fflush(stdout) == EOF) err(2, "write error");
    return 0;
}
