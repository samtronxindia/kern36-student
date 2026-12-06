/* k36pkg-build - make .k36pkg packages on the build host.
 *
 * One package from a directory tree:
 *   k36pkg-build -c CONTROL [-m OWNERS] [--postinst FILE] [--prerm FILE] [-o OUT | -d OUTDIR]
 *                ROOTDIR [PATH...]
 *     CONTROL  a "Key: value" file with at least Package, Version, Description.
 *     ROOTDIR  files to pack, laid out as on the target (ROOTDIR/bin/x -> /bin/x). With PATHs
 *              (absolute, e.g. /bin/x) only those and their parent directories are packed.
 *     OWNERS   ownership map in the .k36fs-owners format (PATH UID GID [MODE], PATH/... for a
 *              subtree); everything else is root:root with the tree's permission bits.
 *
 * The whole system from a manifest (used by `make packages`):
 *   k36pkg-build --manifest FILE --tree STAGEDIR [--add /path=HOSTFILE]... [--version V]
 *                [--scripts DIR] -d OUTDIR
 *     The manifest is a stanza file: a header stanza (Manifest: 1, defaults such as Version,
 *     Maintainer, and Exclude: patterns), then one stanza per package with its control
 *     fields plus Files: (patterns, see below), Postinst:/Prerm: (script files relative to
 *     --scripts) and Optional: yes (skip the package when nothing matches).
 *     Patterns: "/a/b" exactly that path; "/a/..." the directory /a and everything below it;
 *     otherwise a shell glob where * and ? do not match '/'. Every file of the tree goes to
 *     the FIRST package with a matching pattern; a file no package claims is an error, so
 *     nothing is left out of the package database by accident. Parent directories go into
 *     every package that has files below them. */
#include "pkgcore.h"
#include <dirent.h>
#include <errno.h>
#include <fnmatch.h>
#include <getopt.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <sys/stat.h>

/* ---- ownership map ---------------------------------------------------------------------- */
struct owner_rule { char *path; int subtree; uint32_t uid, gid; int has_mode; uint32_t mode; };
static struct owner_rule *orules;
static size_t norules;

static void load_owners(const char *file) {
    char *text;
    if (read_file(file, &text, 0) < 0) pkg_die("%s: %s", file, strerror(errno));
    char *t = text;
    int line = 0;
    for (char *l = strsep(&t, "\n"); l; l = strsep(&t, "\n")) {
        line++;
        char *c = strchr(l, '#');
        if (c) *c = 0;
        char *w[5];
        int n = 0;
        char *save = 0;
        for (char *x = strtok_r(l, " \t", &save); x && n < 5; x = strtok_r(0, " \t", &save)) w[n++] = x;
        if (!n) continue;
        if (n < 3) pkg_die("%s:%d: expected PATH UID GID [MODE]", file, line);
        struct owner_rule r;
        memset(&r, 0, sizeof r);
        size_t pl = strlen(w[0]);
        if (pl > 4 && !strcmp(w[0] + pl - 4, "/...")) { r.subtree = 1; w[0][pl - 4] = 0; }
        r.path = xstrdup(w[0]);
        r.uid = (uint32_t)strtoul(w[1], 0, 10);
        r.gid = (uint32_t)strtoul(w[2], 0, 10);
        if (n >= 4) { r.has_mode = 1; r.mode = (uint32_t)strtoul(w[3], 0, 8); }
        orules = xrealloc(orules, (norules + 1) * sizeof *orules);
        orules[norules++] = r;
    }
    free(text);
}

static void apply_owners(struct fentry *e) {
    for (size_t i = 0; i < norules; i++) {
        struct owner_rule *r = &orules[i];
        int m;
        if (!strcmp(r->path, "/")) m = !r->subtree ? 0 : 1;
        else if (r->subtree) m = str_starts(e->path, r->path) && e->path[strlen(r->path)] == '/';
        else m = !strcmp(e->path, r->path);
        if (!m) continue;
        e->uid = r->uid;
        e->gid = r->gid;
        if (r->has_mode && !r->subtree && e->type != FT_LINK) e->mode = r->mode & 07777;
    }
}

/* ---- collecting entries --------------------------------------------------------------------- */
struct item { struct fentry e; char *src; };     /* src: host file with the data */
struct items { struct item *v; size_t n; };

static int cmp_item(const void *a, const void *b) {
    return strcmp(((const struct item *)a)->e.path, ((const struct item *)b)->e.path);
}

static void add_item(struct items *it, const char *path, const char *src, const struct stat *st) {
    for (size_t i = 0; i < it->n; i++) if (!strcmp(it->v[i].e.path, path)) return;
    struct item x;
    memset(&x, 0, sizeof x);
    x.e.path = xstrdup(path);
    if (S_ISDIR(st->st_mode)) x.e.type = FT_DIR;
    else if (S_ISREG(st->st_mode)) x.e.type = FT_FILE;
    else if (S_ISLNK(st->st_mode)) x.e.type = FT_LINK;
    else pkg_die("%s: only directories, regular files and symlinks can be packaged", src);
    /* No group/other write permission from the build tree (it follows the builder's umask);
     * the ownership map can still give it (/tmp 1777). Same rule as mkfs.k36fs. */
    x.e.mode = x.e.type == FT_LINK ? 0777 : (uint32_t)st->st_mode & 07777 & ~022u;
    if (x.e.type == FT_LINK) {
        char t[PKG_PATH_MAX];
        ssize_t n = readlink(src, t, sizeof t - 1);
        if (n < 0) pkg_die("%s: %s", src, strerror(errno));
        t[n] = 0;
        x.e.target = xstrdup(t);
    }
    x.src = xstrdup(src);
    if (!path_is_clean(path)) pkg_die("unusable path '%s'", path);
    apply_owners(&x.e);
    it->v = xrealloc(it->v, (it->n + 1) * sizeof *it->v);
    it->v[it->n++] = x;
}

static void add_parents(struct items *it, const char *root, const char *path) {
    char *d = path_dirname(path);
    if (strcmp(d, "/")) {
        add_parents(it, root, d);
        char *src = root ? path_join(root, d) : 0;
        struct stat st;
        if (!src || lstat(src, &st) < 0 || !S_ISDIR(st.st_mode)) {
            memset(&st, 0, sizeof st);
            st.st_mode = S_IFDIR | 0755;
        }
        add_item(it, d, src ? src : "/", &st);
        free(src);
    }
    free(d);
}

static void walk(struct items *it, const char *root, const char *rel) {
    char *dir = *rel ? path_join(root, rel) : xstrdup(root);
    DIR *d = opendir(dir);
    if (!d) pkg_die("%s: %s", dir, strerror(errno));
    struct strlist names = { 0, 0, 0 };
    struct dirent *de;
    while ((de = readdir(d))) if (strcmp(de->d_name, ".") && strcmp(de->d_name, "..")) sl_add(&names, de->d_name);
    closedir(d);
    sl_sort(&names);
    for (size_t i = 0; i < names.n; i++) {
        char *r2 = xasprintf("%s/%s", rel, names.v[i]);
        char *src = path_join(root, r2);
        struct stat st;
        if (lstat(src, &st) < 0) pkg_die("%s: %s", src, strerror(errno));
        add_item(it, r2, src, &st);
        if (S_ISDIR(st.st_mode)) walk(it, root, r2);
        free(r2);
        free(src);
    }
    sl_free(&names);
    free(dir);
}

/* ---- writing one package ------------------------------------------------------------------- */
static char *write_package(struct stanza *ctl, struct items *it, const char *postinst, const char *prerm,
                           const char *out, const char *outdir) {
    qsort(it->v, it->n, sizeof *it->v, cmp_item);
    uint64_t isize = 0;
    struct stat st;
    for (size_t i = 0; i < it->n; i++)
        if (it->v[i].e.type == FT_FILE) {
            if (stat(it->v[i].src, &st) < 0) pkg_die("%s: %s", it->v[i].src, strerror(errno));
            isize += (uint64_t)st.st_size;
        }
    char sz[32];
    snprintf(sz, sizeof sz, "%lu", (unsigned long)isize);
    st_set(ctl, "Installed-Size", sz);
    if (!st_get(ctl, "Architecture")) st_set(ctl, "Architecture", PKG_ARCH);
    struct pkginfo info;
    memset(&info, 0, sizeof info);
    info.ctl = *ctl;
    char err[300];
    if (pkginfo_from_ctl(&info, err, sizeof err) < 0) pkg_die("control: %s", err);
    for (size_t i = 0; i < info.conffiles.n; i++) {
        int ok = 0;
        for (size_t k = 0; k < it->n; k++) if (!strcmp(it->v[k].e.path, info.conffiles.v[i]) && it->v[k].e.type == FT_FILE) ok = 1;
        if (!ok) pkg_die("%s: conffile %s is not a regular file in the package", info.name, info.conffiles.v[i]);
    }
    char *path;
    if (out) path = xstrdup(out);
    else {
        struct buf b = { 0 };
        buf_printf(&b, "%s_", info.name);
        for (const char *v = info.version; *v; v++) { if (*v == ':') buf_puts(&b, "%3a"); else buf_add(&b, v, 1); }
        buf_printf(&b, "_%s.k36pkg", info.arch);
        path = path_join(outdir ? outdir : ".", buf_cstr(&b));
        buf_free(&b);
    }
    struct buf ct = { 0 };
    st_write(ctl, &ct);
    struct pkg_writer w;
    uint32_t n = (uint32_t)it->n + (postinst ? 1 : 0) + (prerm ? 1 : 0);
    if (pkgw_create(&w, path, buf_cstr(&ct), n) < 0) pkg_die("%s", w.err);
    for (size_t i = 0; i < it->n; i++) {
        struct item *x = &it->v[i];
        if (pkgw_add(&w, &x->e, x->e.type == FT_FILE ? x->src : 0, 0) < 0) pkg_die("%s", w.err);
    }
    char *text;
    if (postinst) { if (read_file(postinst, &text, 0) < 0) pkg_die("%s: %s", postinst, strerror(errno)); if (pkgw_script(&w, "postinst", text) < 0) pkg_die("%s", w.err); free(text); }
    if (prerm) { if (read_file(prerm, &text, 0) < 0) pkg_die("%s: %s", prerm, strerror(errno)); if (pkgw_script(&w, "prerm", text) < 0) pkg_die("%s", w.err); free(text); }
    if (pkgw_finish(&w) < 0) pkg_die("%s", w.err);
    buf_free(&ct);
    deplist_free(&info.depends); deplist_free(&info.conflicts); deplist_free(&info.provides);
    sl_free(&info.conffiles); sl_free(&info.backups);
    return path;
}

static void free_items(struct items *it) {
    for (size_t i = 0; i < it->n; i++) { fentry_free(&it->v[i].e); free(it->v[i].src); }
    free(it->v);
    it->v = 0; it->n = 0;
}

/* ---- manifest mode -------------------------------------------------------------------------- */
static int pat_match(const char *pat, const char *path) {
    size_t pl = strlen(pat);
    if (pl > 4 && !strcmp(pat + pl - 4, "/...")) {
        return !strncmp(path, pat, pl - 4) && (path[pl - 4] == 0 || path[pl - 4] == '/');
    }
    if (!strpbrk(pat, "*?[")) return !strcmp(pat, path);
    return fnmatch(pat, path, FNM_PATHNAME) == 0;
}

static void words(const char *s, struct strlist *out) {
    if (!s) return;
    char *c = xstrdup(s), *save = 0;
    for (char *w = strtok_r(c, " \t\n", &save); w; w = strtok_r(0, " \t\n", &save)) sl_add(out, w);
    free(c);
}

struct add { char *path, *src; };

static int manifest_mode(const char *manifest, const char *tree, struct add *adds, size_t nadds,
                         const char *version, const char *scripts, const char *outdir, const char *owners) {
    char *text;
    if (read_file(manifest, &text, 0) < 0) pkg_die("%s: %s", manifest, strerror(errno));
    struct stanza *st;
    size_t ns;
    int line;
    if (stanzas_parse(text, &st, &ns, &line) < 0) pkg_die("%s: syntax error at line %d", manifest, line);
    free(text);
    if (!ns || !st_get(&st[0], "Manifest")) pkg_die("%s: the first stanza must be the 'Manifest: 1' header", manifest);
    if (owners) load_owners(owners);
    /* all paths of the tree (plus --add files) */
    struct items all = { 0, 0 };
    walk(&all, tree, "");
    for (size_t i = 0; i < nadds; i++) {
        struct stat s2;
        if (stat(adds[i].src, &s2) < 0) pkg_die("%s: %s", adds[i].src, strerror(errno));
        add_item(&all, adds[i].path, adds[i].src, &s2);
    }
    qsort(all.v, all.n, sizeof *all.v, cmp_item);
    struct strlist excl = { 0, 0, 0 };
    words(st_get(&st[0], "Exclude"), &excl);
    int *owner = xcalloc(all.n ? all.n : 1, sizeof *owner);
    for (size_t i = 0; i < all.n; i++) owner[i] = -1;
    for (size_t i = 0; i < all.n; i++) {
        for (size_t x = 0; x < excl.n; x++) if (pat_match(excl.v[x], all.v[i].e.path)) owner[i] = -2;
        if (owner[i] == -2) continue;
        for (size_t p = 1; p < ns && owner[i] < 0; p++) {
            struct strlist pats = { 0, 0, 0 };
            words(st_get(&st[p], "Files"), &pats);
            for (size_t k = 0; k < pats.n; k++) if (pat_match(pats.v[k], all.v[i].e.path)) { owner[i] = (int)p; break; }
            sl_free(&pats);
        }
    }
    int bad = 0;
    for (size_t i = 0; i < all.n; i++) {
        if (owner[i] != -1) continue;
        if (all.v[i].e.type == FT_DIR) {
            /* a directory is fine if something below it is packaged */
            size_t l = strlen(all.v[i].e.path);
            int used = 0;
            for (size_t k = 0; k < all.n && !used; k++)
                if (owner[k] >= 0 && !strncmp(all.v[k].e.path, all.v[i].e.path, l) && all.v[k].e.path[l] == '/') used = 1;
            if (used) continue;
        }
        pkg_err("%s is not claimed by any package in %s (add it to a Files: line or to Exclude:)", all.v[i].e.path, manifest);
        bad = 1;
    }
    if (bad) return 1;
    int made = 0;
    for (size_t p = 1; p < ns; p++) {
        struct stanza ctl = { 0, 0, 0 };
        for (size_t k = 0; k < st[0].n; k++) {
            const char *key = st[0].f[k].key;
            if (strcasecmp(key, "Manifest") && strcasecmp(key, "Exclude")) st_set(&ctl, key, st[0].f[k].val);
        }
        for (size_t k = 0; k < st[p].n; k++) {
            const char *key = st[p].f[k].key;
            if (strcasecmp(key, "Files") && strcasecmp(key, "Postinst") && strcasecmp(key, "Prerm") && strcasecmp(key, "Optional"))
                st_set(&ctl, key, st[p].f[k].val);
        }
        if (version) st_set(&ctl, "Version", version);
        const char *name = st_get(&ctl, "Package");
        struct items it = { 0, 0 };
        for (size_t i = 0; i < all.n; i++) {
            if (owner[i] != (int)p) continue;
            int from_add = 0;
            for (size_t a = 0; a < nadds; a++) if (!strcmp(adds[a].path, all.v[i].e.path)) from_add = 1;
            add_parents(&it, from_add ? 0 : tree, all.v[i].e.path);
            /* parent directories keep the tree's modes and the ownership map */
            struct stat s2;
            if (lstat(all.v[i].src, &s2) < 0) pkg_die("%s: %s", all.v[i].src, strerror(errno));
            add_item(&it, all.v[i].e.path, all.v[i].src, &s2);
        }
        const char *fl = st_get(&st[p], "Files");
        if (fl && !strcmp(fl, "/...") && it.n)
            for (size_t i = 0; i < it.n; i++)
                if (it.v[i].e.type != FT_DIR)
                    printf("k36pkg-build: warning: %s is only claimed by the catch-all package %s (add it to %s)\n",
                           it.v[i].e.path, name, manifest);
        const char *opt = st_get(&st[p], "Optional");
        if (!it.n) {
            if (opt && !strcasecmp(opt, "yes")) { printf("k36pkg-build: %s: nothing to package (optional, skipped)\n", name); st_free(&ctl); continue; }
            pkg_die("%s: no files matched its Files: patterns", name ? name : "?");
        }
        char *pi = 0, *pr = 0;
        if (st_get(&st[p], "Postinst")) pi = path_join(scripts ? scripts : ".", st_get(&st[p], "Postinst"));
        if (st_get(&st[p], "Prerm")) pr = path_join(scripts ? scripts : ".", st_get(&st[p], "Prerm"));
        char *out = write_package(&ctl, &it, pi, pr, 0, outdir);
        printf("k36pkg-build: %s (%lu entries)\n", out, (unsigned long)it.n);
        made++;
        free(out); free(pi); free(pr);
        free_items(&it);
        st_free(&ctl);
    }
    printf("k36pkg-build: %d packages in %s\n", made, outdir);
    free(owner);
    free_items(&all);
    sl_free(&excl);
    stanzas_free(st, ns);
    return 0;
}

int main(int argc, char **argv) {
    pkg_progname = "k36pkg-build";
    const char *control = 0, *owners = 0, *postinst = 0, *prerm = 0, *out = 0, *outdir = 0;
    const char *manifest = 0, *tree = 0, *version = 0, *scripts = 0;
    struct add *adds = 0;
    size_t nadds = 0;
    static const struct option lo[] = {
        { "control", 1, 0, 'c' }, { "owners", 1, 0, 'm' }, { "postinst", 1, 0, 'P' }, { "prerm", 1, 0, 'R' },
        { "output", 1, 0, 'o' }, { "outdir", 1, 0, 'd' }, { "manifest", 1, 0, 'M' }, { "tree", 1, 0, 'T' },
        { "add", 1, 0, 'A' }, { "version", 1, 0, 'V' }, { "scripts", 1, 0, 'S' }, { 0, 0, 0, 0 } };
    int c;
    while ((c = getopt_long(argc, argv, "c:m:o:d:", lo, 0)) != -1) {
        switch (c) {
        case 'c': control = optarg; break;
        case 'm': owners = optarg; break;
        case 'P': postinst = optarg; break;
        case 'R': prerm = optarg; break;
        case 'o': out = optarg; break;
        case 'd': outdir = optarg; break;
        case 'M': manifest = optarg; break;
        case 'T': tree = optarg; break;
        case 'V': version = optarg; break;
        case 'S': scripts = optarg; break;
        case 'A': {
            char *eq = strchr(optarg, '=');
            if (!eq) pkg_die("--add wants /path=HOSTFILE");
            adds = xrealloc(adds, (nadds + 1) * sizeof *adds);
            adds[nadds].path = xstrndup(optarg, (size_t)(eq - optarg));
            adds[nadds].src = xstrdup(eq + 1);
            nadds++;
            break;
        }
        default: return 2;
        }
    }
    if (manifest) {
        if (!tree || !outdir) pkg_die("--manifest needs --tree DIR and -d OUTDIR");
        return manifest_mode(manifest, tree, adds, nadds, version, scripts, outdir, owners);
    }
    if (!control || optind >= argc) {
        fprintf(stderr, "usage: k36pkg-build -c CONTROL [-m OWNERS] [--postinst F] [--prerm F] [-o OUT|-d DIR] ROOTDIR [PATH...]\n"
                        "       k36pkg-build --manifest FILE --tree DIR [--add /p=FILE]... [--version V] -d OUTDIR\n");
        return 2;
    }
    const char *root = argv[optind++];
    if (owners) load_owners(owners);
    char *text;
    if (read_file(control, &text, 0) < 0) pkg_die("%s: %s", control, strerror(errno));
    struct stanza *st;
    size_t ns;
    int line;
    if (stanzas_parse(text, &st, &ns, &line) < 0 || ns != 1) pkg_die("%s: need exactly one stanza (line %d)", control, line);
    free(text);
    if (version) st_set(&st[0], "Version", version);
    struct items it = { 0, 0 };
    if (optind == argc) walk(&it, root, "");
    else
        for (; optind < argc; optind++) {
            const char *p = argv[optind];
            char *src = path_join(root, p);
            struct stat s2;
            if (lstat(src, &s2) < 0) pkg_die("%s: %s", src, strerror(errno));
            add_parents(&it, root, p);
            add_item(&it, p, src, &s2);
            if (S_ISDIR(s2.st_mode)) walk(&it, root, p);
            free(src);
        }
    char *o = write_package(&st[0], &it, postinst, prerm, out, outdir);
    printf("%s\n", o);
    free(o);
    free_items(&it);
    return 0;
}
