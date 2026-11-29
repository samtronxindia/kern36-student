/* k36pkg-repo - repository maintenance on the build host.
 *
 *   k36pkg-repo keygen SECFILE PUBFILE [COMMENT]     make an Ed25519 key pair (secret 0600)
 *   k36pkg-repo index [-k SECFILE] [--serial N] [--date N] [--valid-days D] [--origin NAME] REPODIR
 *       read every *.k36pkg in REPODIR (fully verified), write REPODIR/INDEX and, with -k,
 *       REPODIR/INDEX.sig. The serial defaults to max(now, previous serial + 1), so it
 *       always increases.
 *   k36pkg-repo sign -k SECFILE FILE                write FILE.sig (same format as INDEX.sig)
 *   k36pkg-repo verify -p PUBFILE FILE              check FILE.sig against PUBFILE
 *   k36pkg-repo mkdb --root DIR REPODIR [NAME...]   write DIR/var/lib/pkg/status (+ scripts)
 *       describing the named packages (default: all) as installed: used to put the package
 *       database on a freshly built image. */
#include "pkgcore.h"
#include "ed25519.h"
#include <dirent.h>
#include <errno.h>
#include <getopt.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

static int cmd_keygen(int argc, char **argv) {
    if (argc < 3) pkg_die("usage: k36pkg-repo keygen SECFILE PUBFILE [COMMENT]");
    uint8_t seed[32], pub[32];
    if (key_generate(seed) < 0) pkg_die("getrandom: %s", strerror(errno));
    if (key_write_pair(argv[1], argv[2], seed, argc > 3 ? argv[3] : "kern36 repository key") < 0)
        pkg_die("cannot write %s / %s: %s (refusing to overwrite an existing secret key)", argv[1], argv[2], strerror(errno));
    ed25519_public_key(pub, seed);
    char id[17];
    key_id(pub, id);
    printf("k36pkg-repo: new key %s: secret %s, public %s\n", id, argv[1], argv[2]);
    return 0;
}

static struct strlist list_packages(const char *dir) {
    struct strlist l = { 0, 0, 0 };
    DIR *d = opendir(dir);
    if (!d) pkg_die("%s: %s", dir, strerror(errno));
    struct dirent *de;
    while ((de = readdir(d))) if (str_ends(de->d_name, ".k36pkg") && de->d_name[0] != '.') sl_add(&l, de->d_name);
    closedir(d);
    sl_sort(&l);
    return l;
}

static int cmd_index(int argc, char **argv) {
    const char *key = 0, *origin = "kern36";
    uint64_t serial = 0, date = 0, valid_days = 0;
    static const struct option lo[] = { { "serial", 1, 0, 's' }, { "date", 1, 0, 'D' }, { "valid-days", 1, 0, 'v' },
                                        { "origin", 1, 0, 'O' }, { 0, 0, 0, 0 } };
    int c;
    optind = 1;
    while ((c = getopt_long(argc, argv, "k:", lo, 0)) != -1) {
        switch (c) {
        case 'k': key = optarg; break;
        case 's': if (parse_u64(optarg, &serial) < 0) pkg_die("bad --serial"); break;
        case 'D': if (parse_u64(optarg, &date) < 0) pkg_die("bad --date"); break;
        case 'v': if (parse_u64(optarg, &valid_days) < 0) pkg_die("bad --valid-days"); break;
        case 'O': origin = optarg; break;
        default: return 2;
        }
    }
    if (optind + 1 != argc) pkg_die("usage: k36pkg-repo index [-k SECFILE] [--serial N] [--date N] [--valid-days D] REPODIR");
    const char *dir = argv[optind];
    if (!date) date = (uint64_t)time(0);
    if (!serial) {
        serial = date;
        char *old = path_join(dir, "INDEX"), *text;
        if (read_file(old, &text, 0) == 0) {
            struct index ix;
            char err[200];
            if (index_parse(text, &ix, -1, err, sizeof err) == 0) {
                if (ix.serial >= serial) serial = ix.serial + 1;
                index_free(&ix);
            }
            free(text);
        }
        free(old);
    }
    struct strlist pk = list_packages(dir);
    struct buf out = { 0 };
    buf_printf(&out, "K36-Index: 1\nOrigin: %s\nArchitecture: %s\nSerial: %lu\nDate: %lu\n", origin, PKG_ARCH,
               (unsigned long)serial, (unsigned long)date);
    if (valid_days) buf_printf(&out, "Valid-Until: %lu\n", (unsigned long)(date + valid_days * 86400));
    buf_puts(&out, "\n");
    for (size_t i = 0; i < pk.n; i++) {
        char *f = path_join(dir, pk.v[i]);
        struct pkginfo p;
        char err[300];
        if (pkg_read_all(f, &p, 0, 0, err, sizeof err) < 0) pkg_die("%s", err);
        uint8_t h[32];
        uint64_t size;
        if (sha256_file(f, h, &size) < 0) pkg_die("%s: %s", f, strerror(errno));
        char hx[65], sz[32];
        hex_encode(hx, h, 32);
        snprintf(sz, sizeof sz, "%lu", (unsigned long)size);
        st_set(&p.ctl, "Filename", pk.v[i]);
        st_set(&p.ctl, "Size", sz);
        st_set(&p.ctl, "SHA256", hx);
        st_write(&p.ctl, &out);
        buf_puts(&out, "\n");
        pkginfo_free(&p);
        free(f);
    }
    char *ip = path_join(dir, "INDEX"), *sp = path_join(dir, "INDEX.sig");
    struct index check;
    char err[300];
    if (index_parse(buf_cstr(&out), &check, -1, err, sizeof err) < 0) pkg_die("generated index does not parse: %s", err);
    index_free(&check);
    if (write_file_atomic(ip, out.p, out.n, 0644) < 0) pkg_die("%s: %s", ip, strerror(errno));
    if (key) {
        uint8_t seed[32];
        if (key_read_secret(key, seed, err, sizeof err) < 0) pkg_die("%s", err);
        char *sig = sig_make(out.p, out.n, seed);
        explicit_bzero(seed, sizeof seed);
        if (write_file_atomic(sp, sig, strlen(sig), 0644) < 0) pkg_die("%s: %s", sp, strerror(errno));
        free(sig);
    } else unlink(sp);
    printf("k36pkg-repo: %s: %lu packages, serial %lu, %s\n", ip, (unsigned long)pk.n, (unsigned long)serial,
           key ? "signed" : "UNSIGNED");
    free(ip); free(sp);
    buf_free(&out);
    sl_free(&pk);
    return 0;
}

static int cmd_sign(int argc, char **argv) {
    const char *key = 0;
    int c;
    optind = 1;
    while ((c = getopt(argc, argv, "k:")) != -1) if (c == 'k') key = optarg; else return 2;
    if (!key || optind + 1 != argc) pkg_die("usage: k36pkg-repo sign -k SECFILE FILE");
    char *text, err[200];
    size_t len;
    if (read_file(argv[optind], &text, &len) < 0) pkg_die("%s: %s", argv[optind], strerror(errno));
    uint8_t seed[32];
    if (key_read_secret(key, seed, err, sizeof err) < 0) pkg_die("%s", err);
    char *sig = sig_make(text, len, seed);
    char *sp = xasprintf("%s.sig", argv[optind]);
    if (write_file_atomic(sp, sig, strlen(sig), 0644) < 0) pkg_die("%s: %s", sp, strerror(errno));
    printf("k36pkg-repo: wrote %s\n", sp);
    return 0;
}

static int cmd_verify(int argc, char **argv) {
    const char *pub = 0;
    int c;
    optind = 1;
    while ((c = getopt(argc, argv, "p:")) != -1) if (c == 'p') pub = optarg; else return 2;
    if (!pub || optind + 1 != argc) pkg_die("usage: k36pkg-repo verify -p PUBFILE FILE");
    struct pubkey k;
    char err[300], *text, *sig;
    size_t len;
    if (key_read_public(pub, &k, err, sizeof err) < 0) pkg_die("%s", err);
    if (read_file(argv[optind], &text, &len) < 0) pkg_die("%s: %s", argv[optind], strerror(errno));
    char *sp = xasprintf("%s.sig", argv[optind]);
    if (read_file(sp, &sig, 0) < 0) pkg_die("%s: %s", sp, strerror(errno));
    if (sig_verify(text, len, sig, &k, 1, err, sizeof err) < 0) { pkg_err("%s", err); return 1; }
    printf("good signature from key %s (%s)\n", k.id, k.comment);
    return 0;
}

static int cmd_mkdb(int argc, char **argv) {
    const char *root = 0;
    static const struct option lo[] = { { "root", 1, 0, 'r' }, { 0, 0, 0, 0 } };
    int c;
    optind = 1;
    while ((c = getopt_long(argc, argv, "", lo, 0)) != -1) if (c == 'r') root = optarg; else return 2;
    if (!root || optind >= argc) pkg_die("usage: k36pkg-repo mkdb --root DIR REPODIR [NAME...]");
    const char *dir = argv[optind++];
    struct strlist pk = list_packages(dir);
    struct db db = { 0, 0 };
    pkg_root = root;
    char *sd = rp(PKG_SCRIPTS);
    if (mkdir_p(sd, 0755) < 0) pkg_die("%s: %s", sd, strerror(errno));
    for (size_t i = 0; i < pk.n; i++) {
        char *f = path_join(dir, pk.v[i]);
        struct pkginfo p;
        char *pi = 0, *pr = 0, err[300];
        if (pkg_read_all(f, &p, &pi, &pr, err, sizeof err) < 0) pkg_die("%s", err);
        int want = optind == argc;
        for (int k = optind; k < argc; k++) if (!strcmp(argv[k], p.name)) want = 1;
        struct pkginfo *dup = db_find(&db, p.name);
        if (!want || (dup && ver_cmp(dup->version, p.version) >= 0)) { pkginfo_free(&p); free(pi); free(pr); free(f); continue; }
        if (dup) { pkginfo_free(dup); *dup = p; }
        else { db.pkgs = xrealloc(db.pkgs, (db.n + 1) * sizeof *db.pkgs); db.pkgs[db.n++] = p; dup = &db.pkgs[db.n - 1]; }
        dup->manual = 1;
        dup->unconfigured = 0;              /* the image is configured as built */
        const char *kinds[2] = { "postinst", "prerm" };
        char *texts[2] = { pi, pr };
        for (int s = 0; s < 2; s++) {
            char *sp = xasprintf("%s/%s.%s", sd, p.name, kinds[s]);
            if (texts[s]) { if (write_file_atomic(sp, texts[s], strlen(texts[s]), 0755) < 0) pkg_die("%s: %s", sp, strerror(errno)); }
            else unlink(sp);
            free(sp);
        }
        free(pi); free(pr); free(f);
    }
    db_sort(&db);
    struct buf b = { 0 };
    db_serialize(&db, &b);
    char *dbp = rp(PKG_DB_FILE);
    if (write_file_atomic(dbp, b.p, b.n, 0644) < 0) pkg_die("%s: %s", dbp, strerror(errno));
    printf("k36pkg-repo: %s: %lu packages installed\n", dbp, (unsigned long)db.n);
    free(dbp); free(sd);
    buf_free(&b);
    db_free(&db);
    sl_free(&pk);
    return 0;
}

int main(int argc, char **argv) {
    pkg_progname = "k36pkg-repo";
    if (argc < 2) {
        fprintf(stderr, "usage: k36pkg-repo keygen|index|sign|verify|mkdb ... (see the comment in tools/pkg/k36pkg-repo.c)\n");
        return 2;
    }
    const char *cmd = argv[1];
    if (!strcmp(cmd, "keygen")) return cmd_keygen(argc - 1, argv + 1);
    if (!strcmp(cmd, "index")) return cmd_index(argc - 1, argv + 1);
    if (!strcmp(cmd, "sign")) return cmd_sign(argc - 1, argv + 1);
    if (!strcmp(cmd, "verify")) return cmd_verify(argc - 1, argv + 1);
    if (!strcmp(cmd, "mkdb")) return cmd_mkdb(argc - 1, argv + 1);
    pkg_die("unknown command %s", cmd);
}
