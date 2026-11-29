/* db.c - the installed-package database, /var/lib/pkg/status.
 *
 * One stanza per installed package: its control fields as shipped, plus
 *   Status: installed | unconfigured     (unconfigured: the postinst script still has to run)
 *   Reason: manual | auto                (auto: installed only to satisfy a dependency)
 *   Files:                               one line per file, fields separated by spaces:
 *    TYPE MODE UID GID SIZE SHA256 PATH [TARGET]
 *   TYPE f (file), c (configuration file), d (directory), l (symlink); MODE in octal; SHA256
 *   is "-" for directories and symlinks; PATH and TARGET escape '\' ' ' newline and tab as
 *   \\ \s \n \t.
 * The file is always replaced as a whole (write the new version to a temporary name,
 * fsync, rename over the old one), so it is either the old or the new database, never a mix.
 * Maintainer scripts of installed packages live in /var/lib/pkg/scripts/NAME.{prerm,postinst}. */
#include "pkgcore.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

const char *pkg_root = "";

char *rp(const char *path) {
    if (!*pkg_root) return xstrdup(path);
    return path_join(pkg_root, path);
}

char *fentry_line(const struct fentry *e) {
    char sha[65];
    char *p = esc_field(e->path), *t = e->target ? esc_field(e->target) : 0;
    char type = e->type == FT_FILE && e->conffile ? 'c' : e->type;
    if (e->type == FT_FILE) hex_encode(sha, e->sha256, 32);
    else strcpy(sha, "-");
    char *s = xasprintf("%c %04o %u %u %lu %s %s%s%s", type, e->mode, e->uid, e->gid,
                        (unsigned long)e->size, sha, p, t ? " " : "", t ? t : "");
    free(p);
    free(t);
    return s;
}

int fentry_parse_line(const char *line, struct fentry *e) {
    memset(e, 0, sizeof *e);
    char *c = xstrdup(line), *save = 0;
    char *f[8];
    int n = 0;
    for (char *w = strtok_r(c, " ", &save); w && n < 8; w = strtok_r(0, " ", &save)) f[n++] = w;
    int ok = n >= 7 && strlen(f[0]) == 1;
    if (ok) {
        char t = f[0][0];
        e->type = t == 'c' ? FT_FILE : t;
        e->conffile = t == 'c';
        e->mode = (uint32_t)strtoul(f[1], 0, 8);
        e->uid = (uint32_t)strtoul(f[2], 0, 10);
        e->gid = (uint32_t)strtoul(f[3], 0, 10);
        e->size = strtoull(f[4], 0, 10);
        if (e->type == FT_FILE) ok = hex_decode(e->sha256, 32, f[5]) == 0;
        else ok = e->type == FT_DIR || e->type == FT_LINK;
        e->path = unesc_field(f[6]);
        if (e->type == FT_LINK) { ok = ok && n == 8; if (n == 8) e->target = unesc_field(f[7]); }
        ok = ok && path_is_clean(e->path);
    }
    free(c);
    if (!ok) fentry_free(e);
    return ok ? 0 : -1;
}

void db_free(struct db *d) {
    for (size_t i = 0; i < d->n; i++) pkginfo_free(&d->pkgs[i]);
    free(d->pkgs);
    d->pkgs = 0; d->n = 0;
}

int db_parse(const char *text, struct db *d, char *err, size_t errlen) {
    struct stanza *st;
    size_t n;
    int line = 0;
    memset(d, 0, sizeof *d);
    if (stanzas_parse(text, &st, &n, &line) < 0) { snprintf(err, errlen, "syntax error at line %d", line); return -1; }
    d->pkgs = xcalloc(n, sizeof *d->pkgs);
    for (size_t i = 0; i < n; i++) {
        struct pkginfo *p = &d->pkgs[d->n++];
        p->ctl = st[i];
        memset(&st[i], 0, sizeof st[i]);
        p->source = -1;
        char e2[200];
        if (pkginfo_from_ctl(p, e2, sizeof e2) < 0) { snprintf(err, errlen, "%s", e2); goto bad; }
        const char *s = st_get(&p->ctl, "Status"), *r = st_get(&p->ctl, "Reason");
        p->unconfigured = s && !strcmp(s, "unconfigured");
        p->manual = !r || strcmp(r, "auto");
        const char *files = st_get(&p->ctl, "Files");
        if (files) {
            char *c = xstrdup(files), *save = 0;
            size_t cap = 0;
            for (char *l = strtok_r(c, "\n", &save); l; l = strtok_r(0, "\n", &save)) {
                l = str_trim(l);
                if (!*l) continue;
                if (p->nfiles == cap) { cap = cap ? cap * 2 : 64; p->files = xrealloc(p->files, cap * sizeof *p->files); }
                if (fentry_parse_line(l, &p->files[p->nfiles]) < 0) {
                    snprintf(err, errlen, "%s: bad file record '%s'", p->name, l);
                    free(c);
                    goto bad;
                }
                p->nfiles++;
            }
            free(c);
            st_del(&p->ctl, "Files");
            pkginfo_from_ctl(p, e2, sizeof e2);      /* re-point name etc. after st_del */
        }
        for (size_t j = 0; j + 1 < d->n; j++)
            if (!strcmp(d->pkgs[j].name, p->name)) { snprintf(err, errlen, "%s installed twice", p->name); goto bad; }
    }
    free(st);
    return 0;
bad:
    for (size_t i = 0; i < n; i++) st_free(&st[i]);
    free(st);
    db_free(d);
    return -1;
}

int db_load(struct db *d, char *err, size_t errlen) {
    char *path = rp(PKG_DB_FILE), *text;
    memset(d, 0, sizeof *d);
    if (read_file(path, &text, 0) < 0) {
        int e = errno;
        free(path);
        if (e == ENOENT) return 0;              /* nothing installed yet */
        snprintf(err, errlen, "%s: %s", PKG_DB_FILE, strerror(e));
        return -1;
    }
    free(path);
    int r = db_parse(text, d, err, errlen);
    free(text);
    return r;
}

static int cmp_pkg(const void *a, const void *b) {
    return strcmp(((const struct pkginfo *)a)->name, ((const struct pkginfo *)b)->name);
}
void db_sort(struct db *d) {
    if (d->n > 1) qsort(d->pkgs, d->n, sizeof *d->pkgs, cmp_pkg);
    char e[200];
    for (size_t i = 0; i < d->n; i++) pkginfo_from_ctl(&d->pkgs[i], e, sizeof e);
}

void db_serialize(const struct db *d, struct buf *out) {
    buf_puts(out, "# kern36 package database: written by pkg, do not edit (docs/packages.md)\n\n");
    for (size_t i = 0; i < d->n; i++) {
        const struct pkginfo *p = &d->pkgs[i];
        struct stanza s = { 0, 0, 0 };
        for (size_t k = 0; k < p->ctl.n; k++) {
            const char *key = p->ctl.f[k].key;
            if (!strcasecmp(key, "Filename") || !strcasecmp(key, "Size") || !strcasecmp(key, "SHA256") ||
                !strcasecmp(key, "Status") || !strcasecmp(key, "Reason") || !strcasecmp(key, "Files"))
                continue;
            st_set(&s, key, p->ctl.f[k].val);
        }
        st_set(&s, "Status", p->unconfigured ? "unconfigured" : "installed");
        st_set(&s, "Reason", p->manual ? "manual" : "auto");
        struct buf f = { 0 };
        for (size_t k = 0; k < p->nfiles; k++) {
            char *l = fentry_line(&p->files[k]);
            buf_puts(&f, "\n");
            buf_puts(&f, l);
            free(l);
        }
        st_set(&s, "Files", buf_cstr(&f));
        buf_free(&f);
        st_write(&s, out);
        buf_puts(out, "\n");
        st_free(&s);
    }
}

struct pkginfo *db_find(const struct db *d, const char *name) {
    for (size_t i = 0; i < d->n; i++) if (!strcmp(d->pkgs[i].name, name)) return &d->pkgs[i];
    return 0;
}

struct pkginfo *db_owner(const struct db *d, const char *path, const struct fentry **ent) {
    struct pkginfo *dir_owner = 0;
    const struct fentry *dir_ent = 0;
    for (size_t i = 0; i < d->n; i++)
        for (size_t k = 0; k < d->pkgs[i].nfiles; k++)
            if (!strcmp(d->pkgs[i].files[k].path, path)) {
                if (d->pkgs[i].files[k].type != FT_DIR) {
                    if (ent) *ent = &d->pkgs[i].files[k];
                    return &d->pkgs[i];
                }
                if (!dir_owner) { dir_owner = &d->pkgs[i]; dir_ent = &d->pkgs[i].files[k]; }
            }
    if (ent) *ent = dir_ent;
    return dir_owner;
}

void pkginfo_copy(struct pkginfo *dst, const struct pkginfo *src) {
    memset(dst, 0, sizeof *dst);
    for (size_t i = 0; i < src->ctl.n; i++) st_set(&dst->ctl, src->ctl.f[i].key, src->ctl.f[i].val);
    char e[200];
    pkginfo_from_ctl(dst, e, sizeof e);
    dst->filename = src->filename ? xstrdup(src->filename) : 0;
    dst->size = src->size;
    memcpy(dst->sha256, src->sha256, 32);
    dst->source = src->source;
    dst->manual = src->manual;
    dst->unconfigured = src->unconfigured;
    if (src->nfiles) {
        dst->files = xcalloc(src->nfiles, sizeof *dst->files);
        for (size_t i = 0; i < src->nfiles; i++) {
            dst->files[i] = src->files[i];
            dst->files[i].path = xstrdup(src->files[i].path);
            dst->files[i].target = src->files[i].target ? xstrdup(src->files[i].target) : 0;
        }
    }
    dst->nfiles = src->nfiles;
}
