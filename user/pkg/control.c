/* control.c - "Key: value" stanzas, the text format used by package control files, the
 * repository index and the installed-package database (RFC 822 style, like Debian's).
 *
 *   Package: sh
 *   Description: the kern36 shell
 *    a continuation line starts with a space;
 *    .
 *    a lone "." on a continuation line is an empty line.
 *
 * Stanzas are separated by one or more blank lines. Lines starting with '#' outside a
 * value are comments. Keys are case-insensitive; the first occurrence wins on lookup. */
#include "pkgcore.h"
#include <stdlib.h>
#include <string.h>
#include <strings.h>

const char *st_get(const struct stanza *s, const char *key) {
    for (size_t i = 0; i < s->n; i++) if (!strcasecmp(s->f[i].key, key)) return s->f[i].val;
    return 0;
}

void st_set(struct stanza *s, const char *key, const char *val) {
    for (size_t i = 0; i < s->n; i++)
        if (!strcasecmp(s->f[i].key, key)) {
            char *v = xstrdup(val);
            free(s->f[i].val);
            s->f[i].val = v;
            return;
        }
    if (s->n == s->cap) { s->cap = s->cap ? s->cap * 2 : 16; s->f = xrealloc(s->f, s->cap * sizeof *s->f); }
    s->f[s->n].key = xstrdup(key);
    s->f[s->n].val = xstrdup(val);
    s->n++;
}

void st_del(struct stanza *s, const char *key) {
    for (size_t i = 0; i < s->n; i++)
        if (!strcasecmp(s->f[i].key, key)) {
            free(s->f[i].key); free(s->f[i].val);
            memmove(&s->f[i], &s->f[i + 1], (s->n - i - 1) * sizeof *s->f);
            s->n--;
            return;
        }
}

void st_free(struct stanza *s) {
    for (size_t i = 0; i < s->n; i++) { free(s->f[i].key); free(s->f[i].val); }
    free(s->f);
    s->f = 0; s->n = s->cap = 0;
}

void st_write(const struct stanza *s, struct buf *out) {
    for (size_t i = 0; i < s->n; i++) {
        buf_printf(out, "%s:", s->f[i].key);
        const char *v = s->f[i].val;
        /* first line on the key line, the rest as continuation lines */
        const char *nl = strchr(v, '\n');
        size_t first = nl ? (size_t)(nl - v) : strlen(v);
        if (first) { buf_puts(out, " "); buf_add(out, v, first); }
        buf_puts(out, "\n");
        while (nl) {
            v = nl + 1;
            nl = strchr(v, '\n');
            size_t len = nl ? (size_t)(nl - v) : strlen(v);
            if (len == 0) buf_puts(out, " .\n");
            else { buf_puts(out, " "); buf_add(out, v, len); buf_puts(out, "\n"); }
        }
    }
}

void stanzas_free(struct stanza *s, size_t n) {
    for (size_t i = 0; i < n; i++) st_free(&s[i]);
    free(s);
}

int stanzas_parse(const char *text, struct stanza **out, size_t *count, int *errline) {
    struct stanza *v = 0;
    size_t n = 0;
    struct stanza cur = { 0, 0, 0 };
    struct buf val = { 0 };
    char *key = 0;
    int line = 0;
    const char *p = text;
    while (*p) {
        const char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        line++;
        char *l = xstrndup(p, len);
        size_t ll = strlen(l);
        if (ll && l[ll - 1] == '\r') l[--ll] = 0;
        p = e ? e + 1 : p + len;
        int blank = 1;
        for (size_t i = 0; i < ll; i++) if (l[i] != ' ' && l[i] != '\t') { blank = 0; break; }
        if (blank || (l[0] == '#' && !key)) {
            if (key) { st_set(&cur, key, buf_cstr(&val)); free(key); key = 0; buf_free(&val); }
            if (blank && cur.n) {
                v = xrealloc(v, (n + 1) * sizeof *v);
                v[n++] = cur;
                memset(&cur, 0, sizeof cur);
            }
            free(l);
            continue;
        }
        if (l[0] == ' ' || l[0] == '\t') {
            if (!key) goto bad;
            char *t = str_trim(l);
            buf_puts(&val, "\n");
            if (strcmp(t, ".")) buf_puts(&val, t);
            free(l);
            continue;
        }
        if (l[0] == '#') { free(l); continue; }     /* comment inside a stanza */
        char *colon = strchr(l, ':');
        if (!colon || colon == l) goto bad;
        if (key) { st_set(&cur, key, buf_cstr(&val)); free(key); key = 0; buf_free(&val); }
        *colon = 0;
        for (char *k = l; *k; k++) if (*k == ' ' || *k == '\t') goto bad;
        key = xstrdup(l);
        buf_puts(&val, str_trim(colon + 1));
        free(l);
        continue;
    bad:
        free(l);
        free(key);
        buf_free(&val);
        st_free(&cur);
        stanzas_free(v, n);
        if (errline) *errline = line;
        return -1;
    }
    if (key) { st_set(&cur, key, buf_cstr(&val)); free(key); }
    buf_free(&val);
    if (cur.n) { v = xrealloc(v, (n + 1) * sizeof *v); v[n++] = cur; }
    *out = v;
    *count = n;
    return (int)n;
}

/* ---- package metadata from a control stanza -------------------------------------------- */

static void split_words(const char *s, struct strlist *out) {
    if (!s) return;
    char *c = xstrdup(s), *save = 0;
    for (char *w = strtok_r(c, " \t\n,", &save); w; w = strtok_r(0, " \t\n,", &save)) sl_add(out, w);
    free(c);
}

int pkginfo_from_ctl(struct pkginfo *p, char *err, size_t errlen) {
    /* may be called again after p->ctl changed: drop what an earlier call derived */
    deplist_free(&p->depends);
    deplist_free(&p->conflicts);
    deplist_free(&p->provides);
    sl_free(&p->conffiles);
    sl_free(&p->backups);
    p->name = st_get(&p->ctl, "Package");
    p->version = st_get(&p->ctl, "Version");
    p->arch = st_get(&p->ctl, "Architecture");
    p->description = st_get(&p->ctl, "Description");
    if (!p->description) p->description = "";
    if (!p->name || !pkg_name_valid(p->name)) {
        snprintf(err, errlen, "missing or bad Package field ('%s')", p->name ? p->name : "");
        return -1;
    }
    if (!p->version || !ver_valid(p->version)) {
        snprintf(err, errlen, "%s: missing or bad Version '%s'", p->name, p->version ? p->version : "");
        return -1;
    }
    if (!p->arch) p->arch = "all";
    if (strcmp(p->arch, PKG_ARCH) && strcmp(p->arch, "all")) {
        snprintf(err, errlen, "%s: architecture '%s' is not %s or all", p->name, p->arch, PKG_ARCH);
        return -1;
    }
    char e2[160];
    if (deplist_parse(st_get(&p->ctl, "Depends"), 1, &p->depends, e2, sizeof e2) < 0) {
        snprintf(err, errlen, "%s: Depends: %s", p->name, e2);
        return -1;
    }
    if (deplist_parse(st_get(&p->ctl, "Conflicts"), 0, &p->conflicts, e2, sizeof e2) < 0) {
        snprintf(err, errlen, "%s: Conflicts: %s", p->name, e2);
        return -1;
    }
    if (deplist_parse(st_get(&p->ctl, "Provides"), 0, &p->provides, e2, sizeof e2) < 0) {
        snprintf(err, errlen, "%s: Provides: %s", p->name, e2);
        return -1;
    }
    for (size_t i = 0; i < p->provides.n; i++)
        if (p->provides.d[i].alt[0].op != REL_ANY) {
            snprintf(err, errlen, "%s: Provides: versioned provides are not supported", p->name);
            return -1;
        }
    split_words(st_get(&p->ctl, "Conffiles"), &p->conffiles);
    split_words(st_get(&p->ctl, "Backup-Files"), &p->backups);
    for (size_t i = 0; i < p->conffiles.n; i++)
        if (!path_is_clean(p->conffiles.v[i])) { snprintf(err, errlen, "%s: bad conffile path '%s'", p->name, p->conffiles.v[i]); return -1; }
    for (size_t i = 0; i < p->backups.n; i++) {
        char *path;
        const char *bk = backup_name(p->backups.v[i], &path);
        int ok = path_is_clean(path) && path_is_clean(bk);
        free(path);
        free((char *)bk);
        if (!ok) { snprintf(err, errlen, "%s: bad Backup-Files entry '%s'", p->name, p->backups.v[i]); return -1; }
    }
    const char *is = st_get(&p->ctl, "Installed-Size");
    p->installed_size = 0;
    if (is && parse_u64(is, &p->installed_size) < 0) {
        snprintf(err, errlen, "%s: bad Installed-Size '%s'", p->name, is);
        return -1;
    }
    return 0;
}

/* Backup-Files entries: "PATH=BACKUP" or "PATH" (backup PATH.old). Both returned malloc'd. */
const char *backup_name(const char *spec, char **path) {
    const char *eq = strchr(spec, '=');
    if (eq) { *path = xstrndup(spec, (size_t)(eq - spec)); return xstrdup(eq + 1); }
    *path = xstrdup(spec);
    return xasprintf("%s.old", spec);
}

void fentry_free(struct fentry *e) { free(e->path); free(e->target); e->path = e->target = 0; }

void pkginfo_free(struct pkginfo *p) {
    st_free(&p->ctl);
    deplist_free(&p->depends);
    deplist_free(&p->conflicts);
    deplist_free(&p->provides);
    sl_free(&p->conffiles);
    sl_free(&p->backups);
    free(p->filename);
    for (size_t i = 0; i < p->nfiles; i++) fentry_free(&p->files[i]);
    free(p->files);
    memset(p, 0, sizeof *p);
}
