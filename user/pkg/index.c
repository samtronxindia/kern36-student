/* index.c - the repository index (INDEX), a stanza file:
 *
 *   K36-Index: 1                 <- header stanza
 *   Origin: kern36
 *   Architecture: x86_64
 *   Serial: 1763800000           <- strictly increasing with every publication
 *   Date: 1763800000             <- Unix seconds when the index was made
 *   Valid-Until: 1766400000      <- optional; pkg refuses the index after this time
 *
 *   Package: sh                  <- one stanza per package: its control fields plus
 *   Version: 5.0-1
 *   ...
 *   Filename: sh_5.0-1_x86_64.k36pkg
 *   Size: 123456
 *   SHA256: <64 hex digits>
 *
 * The index is signed (INDEX.sig, see sign.c); the signature covers Serial/Date, so an
 * attacker can neither change a package's hash nor replay an older index unnoticed. */
#include "pkgcore.h"
#include <stdlib.h>
#include <string.h>

void index_free(struct index *ix) {
    st_free(&ix->hdr);
    for (size_t i = 0; i < ix->n; i++) pkginfo_free(&ix->pkgs[i]);
    free(ix->pkgs);
    memset(ix, 0, sizeof *ix);
}

int index_parse(const char *text, struct index *ix, int source, char *err, size_t errlen) {
    memset(ix, 0, sizeof *ix);
    struct stanza *st;
    size_t n;
    int line = 0;
    if (stanzas_parse(text, &st, &n, &line) < 0) { snprintf(err, errlen, "syntax error at line %d", line); return -1; }
    if (n == 0 || !st_get(&st[0], "K36-Index")) {
        snprintf(err, errlen, "not a kern36 package index");
        stanzas_free(st, n);
        return -1;
    }
    if (strcmp(st_get(&st[0], "K36-Index"), "1")) {
        snprintf(err, errlen, "index format %s not supported (this pkg understands 1)", st_get(&st[0], "K36-Index"));
        stanzas_free(st, n);
        return -1;
    }
    ix->hdr = st[0];
    const char *s = st_get(&ix->hdr, "Serial"), *d = st_get(&ix->hdr, "Date"), *v = st_get(&ix->hdr, "Valid-Until");
    if (!s || parse_u64(s, &ix->serial) < 0 || !d || parse_u64(d, &ix->date) < 0 ||
        (v && parse_u64(v, &ix->valid_until) < 0)) {
        snprintf(err, errlen, "index header needs numeric Serial and Date fields");
        for (size_t i = 1; i < n; i++) st_free(&st[i]);
        free(st);
        st_free(&ix->hdr);
        return -1;
    }
    ix->pkgs = xcalloc(n, sizeof *ix->pkgs);
    for (size_t i = 1; i < n; i++) {
        struct pkginfo *p = &ix->pkgs[ix->n];
        p->ctl = st[i];
        memset(&st[i], 0, sizeof st[i]);
        p->source = source;
        ix->n++;
        char e2[200];
        if (pkginfo_from_ctl(p, e2, sizeof e2) < 0) { snprintf(err, errlen, "%s", e2); goto bad; }
        const char *fn = st_get(&p->ctl, "Filename"), *sz = st_get(&p->ctl, "Size"), *sh = st_get(&p->ctl, "SHA256");
        if (!fn || !sz || !sh) { snprintf(err, errlen, "%s: Filename, Size and SHA256 are required", p->name); goto bad; }
        char *abs = xasprintf("/%s", fn);
        int clean = path_is_clean(abs);
        free(abs);
        if (!clean) { snprintf(err, errlen, "%s: unsafe Filename '%s'", p->name, fn); goto bad; }
        if (parse_u64(sz, &p->size) < 0 || hex_decode(p->sha256, 32, sh) < 0) {
            snprintf(err, errlen, "%s: bad Size or SHA256", p->name);
            goto bad;
        }
        p->filename = xstrdup(fn);
        for (size_t j = 0; j + 1 < ix->n; j++)
            if (!strcmp(ix->pkgs[j].name, p->name) && !ver_cmp(ix->pkgs[j].version, p->version)) {
                snprintf(err, errlen, "%s %s listed twice", p->name, p->version);
                goto bad;
            }
    }
    free(st);
    return 0;
bad:
    for (size_t i = 1; i < n; i++) st_free(&st[i]);
    free(st);
    index_free(ix);
    return -1;
}
