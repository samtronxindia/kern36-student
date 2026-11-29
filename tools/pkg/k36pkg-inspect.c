/* k36pkg-inspect - look inside packages and indexes.
 *
 *   k36pkg-inspect FILE.k36pkg            control fields, scripts, every entry; verifies all
 *                                         checksums (exit 1 if anything is wrong)
 *   k36pkg-inspect -x DIR FILE.k36pkg     also extract the entries below DIR (no owners)
 *   k36pkg-inspect -i REPODIR [-p PUB]    the index: header, packages; with -p the signature,
 *                                         and every listed package's size and SHA-256 */
#include "pkgcore.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

static int show_package(const char *path, const char *xdir) {
    struct pkg_reader r;
    if (pkgr_open(&r, path) < 0) { pkg_err("%s", r.err); return 1; }
    printf("== %s\n-- control:\n%s", path, r.control);
    printf("-- entries:\n");
    int n = 0;
    for (;;) {
        struct fentry e;
        int k = pkgr_next(&r, &e);
        if (k < 0) { pkg_err("%s: %s", path, r.err); pkgr_close(&r); return 1; }
        if (k == 0) break;
        char sha[65] = "-";
        if (e.type == FT_FILE) hex_encode(sha, e.sha256, 32);
        printf("%c %04o %5u %5u %9lu %.16s %s%s%s\n", e.type, e.mode, e.uid, e.gid, (unsigned long)e.size, sha,
               e.path, e.target ? " -> " : "", e.target ? e.target : "");
        if (xdir) {
            char *dst = path_join(xdir, e.path);
            if (e.type == FT_DIR) mkdir_p(dst, 0755);
            else if (e.type == FT_LINK) { unlink(dst); if (symlink(e.target, dst) < 0) pkg_err("%s: %s", dst, strerror(errno)); }
            else {
                int fd = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0600);
                if (fd < 0) pkg_die("%s: %s", dst, strerror(errno));
                char b[65536];
                ssize_t m;
                while ((m = pkgr_read(&r, b, sizeof b)) > 0) write_all(fd, b, (size_t)m);
                close(fd);
                if (m < 0) { pkg_err("%s", r.err); return 1; }
                chmod(dst, e.mode & 0777);
            }
            free(dst);
        }
        fentry_free(&e);
        n++;
    }
    if (r.postinst) printf("-- postinst:\n%s", r.postinst);
    if (r.prerm) printf("-- prerm:\n%s", r.prerm);
    printf("-- %d entries, all checksums OK\n", n);
    pkgr_close(&r);
    return 0;
}

static int show_index(const char *dir, const char *pub) {
    char *ip = path_join(dir, "INDEX"), *sp = path_join(dir, "INDEX.sig"), *text, *sig, err[300];
    size_t len;
    int bad = 0;
    if (read_file(ip, &text, &len) < 0) pkg_die("%s: %s", ip, strerror(errno));
    if (pub) {
        struct pubkey k;
        if (key_read_public(pub, &k, err, sizeof err) < 0) pkg_die("%s", err);
        if (read_file(sp, &sig, 0) < 0) { printf("signature: MISSING (%s)\n", sp); bad = 1; }
        else if (sig_verify(text, len, sig, &k, 1, err, sizeof err) < 0) { printf("signature: %s\n", err); bad = 1; }
        else printf("signature: good (key %s, %s)\n", k.id, k.comment);
    }
    struct index ix;
    if (index_parse(text, &ix, -1, err, sizeof err) < 0) pkg_die("%s: %s", ip, err);
    printf("serial %lu, date %lu%s, %lu packages\n", (unsigned long)ix.serial, (unsigned long)ix.date,
           ix.valid_until ? " (expires)" : "", (unsigned long)ix.n);
    for (size_t i = 0; i < ix.n; i++) {
        const struct pkginfo *p = &ix.pkgs[i];
        char *f = path_join(dir, p->filename);
        uint8_t h[32];
        uint64_t size;
        const char *state = "ok";
        if (sha256_file(f, h, &size) < 0) state = "MISSING";
        else if (size != p->size || memcmp(h, p->sha256, 32)) state = "CHECKSUM MISMATCH";
        if (strcmp(state, "ok")) bad = 1;
        printf("  %-16s %-12s %9lu  %s\n", p->name, p->version, (unsigned long)p->size, state);
        free(f);
    }
    index_free(&ix);
    return bad;
}

int main(int argc, char **argv) {
    pkg_progname = "k36pkg-inspect";
    const char *xdir = 0, *idir = 0, *pub = 0;
    int c;
    while ((c = getopt(argc, argv, "x:i:p:")) != -1) {
        if (c == 'x') xdir = optarg;
        else if (c == 'i') idir = optarg;
        else if (c == 'p') pub = optarg;
        else return 2;
    }
    if (idir) return show_index(idir, pub);
    if (optind >= argc) { fprintf(stderr, "usage: k36pkg-inspect [-x DIR] FILE.k36pkg... | -i REPODIR [-p PUBKEY]\n"); return 2; }
    int rc = 0;
    for (; optind < argc; optind++) rc |= show_package(argv[optind], xdir);
    return rc;
}
