/* test_pkg.c - unit tests of the package system's building blocks, run on the host with
 * AddressSanitizer and UndefinedBehaviorSanitizer (make -C tools/pkg test):
 * SHA-512 (FIPS 180-4 examples), Ed25519 (RFC 8032 section 7.1 vectors, sign/verify
 * consistency, rejection of modified messages/signatures/keys, non-canonical S), version
 * order, dependency parsing, stanzas, the archive format (round trip and corruption),
 * signatures over indexes, the index parser, the database format, and the solver.
 *   test_pkg --vectors FILE   cross-check against lines "seed pub msg sig" (hex) made by a
 *                             reference implementation (tests/ed25519_ref.py) */
#include "pkgcore.h"
#include "ed25519.h"
#include "sha512.h"
#include <sha256.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

static int fails, passes;
#define CHECK(cond, ...) do { if (cond) passes++; else { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static void unhex(uint8_t *out, const char *h) { hex_decode(out, strlen(h) / 2, h); }

static void test_sha512(void) {
    uint8_t d[64];
    char hx[129];
    sha512("abc", 3, d);
    hex_encode(hx, d, 64);
    CHECK(!strcmp(hx, "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f"), "sha512(abc) %s", hx);
    sha512("", 0, d);
    hex_encode(hx, d, 64);
    CHECK(!strcmp(hx, "cf83e1357eefb8bdf1542850d66d8007d620e4050b5715dc83f4a921d36ce9ce47d0d13c5d85f2b0ff8318d2877eec2f63b931bd47417a81a538327af927da3e"), "sha512('') %s", hx);
    const char *m = "abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu";
    sha512(m, strlen(m), d);
    hex_encode(hx, d, 64);
    CHECK(!strcmp(hx, "8e959b75dae313da8cf4f72814fc143f8f7779c6eb9f7fa17299aeadb6889018501d289e4900f7e4331b99dec4b5433ac7d329eeb6dd26545e96e55b874be909"), "sha512(896-bit) %s", hx);
    struct sha512 c;
    sha512_init(&c);
    char a[1000];
    memset(a, 'a', sizeof a);
    for (int i = 0; i < 1000; i++) sha512_update(&c, a, sizeof a);
    sha512_final(&c, d);
    hex_encode(hx, d, 64);
    CHECK(!strcmp(hx, "e718483d0ce769644e2e42c7bc15b4638e1f98b13b2044285632a803afa973ebde0ff244877ea60a4cb0432ce577c31beb009c5c2c49aa2e4eadb217ad8cc09b"), "sha512(million a) %s", hx);
}

struct rfcvec { const char *sk, *pk, *msg, *sig; };
static const struct rfcvec rfc[] = {
    { "9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60",
      "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a", "",
      "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e065224901555fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b" },
    { "4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4fb8a6fb",
      "3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c", "72",
      "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00" },
    { "c5aa8df43f9f837bedb7442f31dcb7b166d38535076f094b85ce3a2e0b4458f7",
      "fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025", "af82",
      "6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac18ff9b538d16f290ae67f760984dc6594a7c15e9716ed28dc027beceea1ec40a" },
    { "833fe62409237b9d62ec77587520911e9a759cec1d19755b7da901b96dca3d42",
      "ec172b93ad5e563bf4932c70e1245034c35467ef2efd4d64ebf819683467e2bf",
      "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f",
      "dc2a4459e7369633a52b1bf277839a00201009a3efbf3ecb69bea2186c26b58909351fc9ac90b3ecfdfbc7c66431e0303dca179c138ac17ad9bef1177331a704" },
};

static void test_ed25519(void) {
    for (size_t i = 0; i < sizeof rfc / sizeof rfc[0]; i++) {
        uint8_t sk[32], pk[32], wantpk[32], sig[64], wantsig[64], msg[64];
        size_t ml = strlen(rfc[i].msg) / 2;
        unhex(sk, rfc[i].sk); unhex(wantpk, rfc[i].pk); unhex(wantsig, rfc[i].sig); unhex(msg, rfc[i].msg);
        ed25519_public_key(pk, sk);
        CHECK(!memcmp(pk, wantpk, 32), "RFC 8032 vector %zu: public key", i + 1);
        ed25519_sign(sig, msg, ml, sk, pk);
        CHECK(!memcmp(sig, wantsig, 64), "RFC 8032 vector %zu: signature", i + 1);
        CHECK(ed25519_verify(wantsig, msg, ml, wantpk), "RFC 8032 vector %zu: verify", i + 1);
        uint8_t m2[65];
        memcpy(m2, msg, ml);
        m2[ml] = 0;
        CHECK(!ed25519_verify(wantsig, m2, ml + 1, wantpk), "vector %zu: longer message rejected", i + 1);
        for (int b = 0; b < 512; b += 37) {
            uint8_t s2[64];
            memcpy(s2, wantsig, 64);
            s2[b / 8] ^= (uint8_t)(1 << (b % 8));
            CHECK(!ed25519_verify(s2, msg, ml, wantpk), "vector %zu: signature bit %d flip rejected", i + 1, b);
        }
        uint8_t p2[32];
        memcpy(p2, wantpk, 32);
        p2[3] ^= 4;
        CHECK(!ed25519_verify(wantsig, msg, ml, p2), "vector %zu: other key rejected", i + 1);
    }
    /* S >= L must be rejected (malleability): S + L is a valid scalar mod L but not canonical */
    {
        uint8_t sk[32], pk[32], sig[64];
        unhex(sk, rfc[0].sk);
        ed25519_public_key(pk, sk);
        ed25519_sign(sig, "x", 1, sk, pk);
        static const uint8_t L[32] = { 0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58, 0xd6, 0x9c, 0xf7, 0xa2, 0xde, 0xf9, 0xde, 0x14,
                                       0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x10 };
        unsigned carry = 0;
        for (int i = 0; i < 32; i++) { unsigned v = sig[32 + i] + L[i] + carry; sig[32 + i] = (uint8_t)v; carry = v >> 8; }
        CHECK(!ed25519_verify(sig, "x", 1, pk), "non-canonical S (S+L) rejected");
    }
    /* random keys: sign/verify consistency */
    uint8_t seed[32];
    for (int i = 0; i < 200; i++) {
        key_generate(seed);
        uint8_t pk[32], sig[64], msg[300];
        size_t ml = (size_t)(i * 7 % 300);
        for (size_t k = 0; k < ml; k++) msg[k] = (uint8_t)(k * 31 + i);
        ed25519_public_key(pk, seed);
        ed25519_sign(sig, msg, ml, seed, pk);
        CHECK(ed25519_verify(sig, msg, ml, pk), "random key %d verifies", i);
        if (ml) { msg[ml / 2] ^= 1; CHECK(!ed25519_verify(sig, msg, ml, pk), "random key %d: changed message rejected", i); }
    }
}

static int vectors(const char *file) {
    char *text;
    if (read_file(file, &text, 0) < 0) { printf("FAIL cannot read %s\n", file); return 1; }
    int n = 0, bad = 0;
    char *save = 0;
    for (char *l = strtok_r(text, "\n", &save); l; l = strtok_r(0, "\n", &save)) {
        char *f[4], *s2 = 0;
        int k = 0;
        for (char *w = strtok_r(l, " ", &s2); w && k < 4; w = strtok_r(0, " ", &s2)) f[k++] = w;
        if (k == 3) { f[3] = f[2]; f[2] = (char *)""; }       /* empty message */
        else if (k != 4) continue;
        if (!strcmp(f[2], "-")) f[2] = (char *)"";
        size_t ml = strlen(f[2]) / 2;
        uint8_t seed[32], pub[32], want[32], sig[64], wsig[64], *msg = xmalloc(ml + 1);
        unhex(seed, f[0]); unhex(want, f[1]); unhex(wsig, f[3]); hex_decode(msg, ml, f[2]);
        ed25519_public_key(pub, seed);
        ed25519_sign(sig, msg, ml, seed, pub);
        int ok = !memcmp(pub, want, 32) && !memcmp(sig, wsig, 64) && ed25519_verify(wsig, msg, ml, want);
        if (ok && ml) { msg[0] ^= 0x80; ok = !ed25519_verify(wsig, msg, ml, want); }
        if (!ok) { bad++; if (bad < 5) printf("FAIL vector %d (seed %s)\n", n, f[0]); }
        free(msg);
        n++;
    }
    free(text);
    printf("%s: Ed25519 cross-check against the reference: %d vectors, %d mismatches\n", bad ? "FAIL" : "PASS", n, bad);
    return bad != 0 || n == 0;
}

static void test_versions(void) {
    static const char *order[] = { "0.9", "1.0~rc1", "1.0~rc2", "1.0", "1.0-1", "1.0-1.1", "1.0-2", "1.0a",
                                   "1.0+fix", "1.0.1", "1.2", "1.10", "1.10.0~beta", "1.10.0", "2", "10", "1:0.1", "1:0.2", "2:0.0" };
    size_t n = sizeof order / sizeof order[0];
    for (size_t i = 0; i < n; i++) {
        CHECK(ver_valid(order[i]), "valid %s", order[i]);
        for (size_t j = 0; j < n; j++) {
            int c = ver_cmp(order[i], order[j]), want = i < j ? -1 : i > j;
            CHECK(c == want, "ver_cmp(%s, %s) = %d, want %d", order[i], order[j], c, want);
        }
    }
    /* the published-update scheme (docs/updates.md): 5.0+N, N = commits on main; every one is
     * newer than the default 5.0-1 of a locally built image */
    static const char *upd[] = { "5.0-1", "5.0-2", "5.0+1", "5.0+9", "5.0+10", "5.0+99", "5.0+100", "5.0+1234" };
    for (size_t i = 0; i + 1 < sizeof upd / sizeof upd[0]; i++)
        CHECK(ver_valid(upd[i + 1]) && ver_cmp(upd[i], upd[i + 1]) < 0, "update scheme: %s < %s", upd[i], upd[i + 1]);
    CHECK(ver_cmp("1.0", "1.0-0") == 0, "no revision equals revision 0");
    CHECK(ver_cmp("1.01", "1.1") == 0, "leading zeros");
    CHECK(ver_cmp("0:1.0", "1.0") == 0, "epoch 0");
    static const char *bad[] = { "", "a1", "1.0-", "1:", ":1", "1.0 x", "x:1", "1_0", "-1" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) CHECK(!ver_valid(bad[i]), "invalid '%s'", bad[i]);
    CHECK(relop_holds("1.0", REL_GE, "1.0") && relop_holds("1.1", REL_GT, "1.0") && !relop_holds("1.0", REL_LT, "1.0") &&
          relop_holds("0.9", REL_LE, "1.0") && relop_holds("2", REL_EQ, "2"), "relations");
}

static void test_base64(void) {
    /* RFC 4648 section 10 */
    static const char *in[] = { "", "f", "fo", "foo", "foob", "fooba", "foobar", "e2e:s3cret:pw" };
    static const char *out[] = { "", "Zg==", "Zm8=", "Zm9v", "Zm9vYg==", "Zm9vYmE=", "Zm9vYmFy", "ZTJlOnMzY3JldDpwdw==" };
    for (size_t i = 0; i < sizeof in / sizeof in[0]; i++) {
        char *b = base64_encode(in[i], strlen(in[i]));
        CHECK(!strcmp(b, out[i]), "base64('%s') = '%s', want '%s'", in[i], b, out[i]);
        free(b);
    }
}

static void test_deps(void) {
    struct deplist l;
    char err[200];
    CHECK(deplist_parse("a, b (>= 1.0), c | d (<< 2.0-1), e(=3)", 1, &l, err, sizeof err) == 0, "parse deps: %s", err);
    CHECK(l.n == 4 && l.d[2].nalt == 2 && l.d[1].alt[0].op == REL_GE && !strcmp(l.d[1].alt[0].ver, "1.0") &&
          l.d[2].alt[1].op == REL_LT && l.d[3].alt[0].op == REL_EQ, "dep structure");
    char *s = dep_str(&l.d[2]);
    CHECK(!strcmp(s, "c | d (<< 2.0-1)"), "dep_str %s", s);
    free(s);
    deplist_free(&l);
    CHECK(deplist_parse("a | b", 0, &l, err, sizeof err) < 0, "alternatives refused in conflicts");
    CHECK(deplist_parse("a (> 1)", 1, &l, err, sizeof err) < 0, "'>' refused");
    CHECK(deplist_parse("A", 1, &l, err, sizeof err) < 0, "upper case name refused");
    CHECK(deplist_parse("a (>= 1", 1, &l, err, sizeof err) < 0, "missing parenthesis");
    CHECK(deplist_parse("a,,b", 1, &l, err, sizeof err) < 0, "empty element");
    CHECK(deplist_parse("", 1, &l, err, sizeof err) == 0 && l.n == 0, "empty list");
}

static void test_stanzas(void) {
    const char *t = "# comment\nPackage: x\nDescription: one\n two\n .\n three\n\n\nPackage: y\nversion: 1\n";
    struct stanza *s;
    size_t n;
    int line;
    CHECK(stanzas_parse(t, &s, &n, &line) == 2, "two stanzas");
    CHECK(!strcmp(st_get(&s[0], "description"), "one\ntwo\n\nthree"), "continuation lines '%s'", st_get(&s[0], "description"));
    CHECK(!strcmp(st_get(&s[1], "Version"), "1"), "case-insensitive keys");
    struct buf b = { 0 };
    st_write(&s[0], &b);
    struct stanza *s2;
    size_t n2;
    CHECK(stanzas_parse(buf_cstr(&b), &s2, &n2, &line) == 1 && !strcmp(st_get(&s2[0], "Description"), st_get(&s[0], "Description")), "round trip");
    stanzas_free(s2, n2);
    buf_free(&b);
    stanzas_free(s, n);
    CHECK(stanzas_parse(" leading continuation\n", &s, &n, &line) < 0, "continuation without key");
    CHECK(stanzas_parse("No colon here\n", &s, &n, &line) < 0, "no colon");
    char *e = esc_field("a b\\c\nd"), *u = unesc_field(e);
    CHECK(!strcmp(e, "a\\sb\\\\c\\nd") && !strcmp(u, "a b\\c\nd"), "escaping %s", e);
    free(e); free(u);
    CHECK(path_is_clean("/a/b") && !path_is_clean("/a//b") && !path_is_clean("/a/./b") && !path_is_clean("/a/../b") &&
          !path_is_clean("a/b") && !path_is_clean("/a/") && !path_is_clean("/"), "path_is_clean");
}

static char tmpdir[256];

static void write_text(const char *path, const char *text) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    write_all(fd, text, strlen(text));
    close(fd);
}

static char *make_pkg(const char *name, const char *ver, const char *extra) {
    char *path = xasprintf("%s/%s_%s.k36pkg", tmpdir, name, ver);
    char *ctl = xasprintf("Package: %s\nVersion: %s\nArchitecture: x86_64\nDescription: test\n%s", name, ver, extra);
    struct pkg_writer w;
    char *data = xasprintf("data of %s %s\n", name, ver);
    struct fentry d = { FT_DIR, 0755, 0, 0, 0, { 0 }, (char *)"/opt", 0, 0 };
    struct fentry f = { FT_FILE, 04755, 0, 0, strlen(data), { 0 }, xasprintf("/opt/%s", name), 0, 0 };
    struct fentry l = { FT_LINK, 0777, 0, 0, 0, { 0 }, xasprintf("/opt/%s.link", name), (char *)"target", 0 };
    struct fentry z = { FT_FILE, 0600, 1000, 100, 0, { 0 }, xasprintf("/opt/%s.zero", name), 0, 0 };
    CHECK(pkgw_create(&w, path, ctl, 5) == 0, "create %s", w.err);
    CHECK(pkgw_add(&w, &d, 0, 0) == 0 && pkgw_add(&w, &f, 0, data) == 0 && pkgw_add(&w, &l, 0, 0) == 0 &&
          pkgw_add(&w, &z, 0, "") == 0 && pkgw_script(&w, "postinst", "echo hi\n") == 0, "add: %s", w.err);
    CHECK(pkgw_finish(&w) == 0, "finish: %s", w.err);
    free(f.path); free(l.path); free(z.path); free(ctl); free(data);
    return path;
}

static void test_archive(void) {
    char *p = make_pkg("arc", "1.0", "Conffiles: /opt/arc.zero\n");
    struct pkginfo info;
    char *pi = 0, *pr = 0, err[300];
    CHECK(pkg_read_all(p, &info, &pi, &pr, err, sizeof err) == 0, "read back: %s", err);
    CHECK(info.nfiles == 4 && info.files[1].mode == 04755 && info.files[2].type == FT_LINK &&
          !strcmp(info.files[2].target, "target") && info.files[3].uid == 1000 && info.files[3].gid == 100 &&
          info.files[3].conffile && pi && !strcmp(pi, "echo hi\n") && !pr, "entries round-trip (modes, setuid, owners, link, script)");
    pkginfo_free(&info);
    free(pi);
    char *text;
    size_t len;
    read_file(p, &text, &len);
    /* every single-byte corruption must be detected */
    int undetected = 0;
    for (size_t off = 0; off < len; off++) {
        char *q = xasprintf("%s.bad", p);
        text[off] ^= 0x01;
        int fd = open(q, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        write_all(fd, text, len);
        close(fd);
        text[off] ^= 0x01;
        if (pkg_read_all(q, &info, 0, 0, err, sizeof err) == 0) { undetected++; pkginfo_free(&info); }
        unlink(q);
        free(q);
    }
    CHECK(undetected == 0, "all %zu single-byte corruptions detected (%d were not)", len, undetected);
    for (size_t cut = 0; cut < len; cut += 7) {
        char *q = xasprintf("%s.cut", p);
        int fd = open(q, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        write_all(fd, text, cut);
        close(fd);
        int r = pkg_read_all(q, &info, 0, 0, err, sizeof err);
        CHECK(r < 0, "truncation at %zu detected", cut);
        if (r == 0) pkginfo_free(&info);
        unlink(q);
        free(q);
    }
    free(text);
    free(p);
    /* paths are checked by the writer and the reader */
    struct pkg_writer w;
    char *q = xasprintf("%s/bad.k36pkg", tmpdir);
    pkgw_create(&w, q, "Package: b\nVersion: 1\n", 1);
    struct fentry bad = { FT_FILE, 0644, 0, 0, 1, { 0 }, (char *)"/a/../etc/passwd", 0, 0 };
    CHECK(pkgw_add(&w, &bad, 0, "x") < 0, "writer refuses '..'");
    close(w.fd);
    free(q);
}

static void test_signatures(void) {
    uint8_t seed[32], seed2[32];
    key_generate(seed);
    key_generate(seed2);
    char *sec = xasprintf("%s/k.sec", tmpdir), *pub = xasprintf("%s/k.pub", tmpdir);
    unlink(sec);
    CHECK(key_write_pair(sec, pub, seed, "unit test") == 0, "write key pair");
    CHECK(key_write_pair(sec, pub, seed, "again") < 0, "refuses to overwrite a secret key");
    struct stat st;
    CHECK(stat(sec, &st) == 0 && (st.st_mode & 0777) == 0600, "secret key mode 0600");
    uint8_t back[32];
    char err[300];
    CHECK(key_read_secret(sec, back, err, sizeof err) == 0 && !memcmp(back, seed, 32), "read secret back");
    struct pubkey k[2];
    CHECK(key_read_public(pub, &k[1], err, sizeof err) == 0, "read public: %s", err);
    uint8_t p2[32];
    ed25519_public_key(p2, seed2);
    memcpy(k[0].key, p2, 32);
    key_id(p2, k[0].id);
    k[0].file = xstrdup("other"); k[0].comment = xstrdup("other");
    const char *data = "K36-Index: 1\nSerial: 5\nDate: 5\n\n";
    char *sig = sig_make(data, strlen(data), seed);
    CHECK(sig_verify(data, strlen(data), sig, k, 2, err, sizeof err) == 1, "signature verifies with the right key: %s", err);
    CHECK(sig_verify(data, strlen(data) - 1, sig, k, 2, err, sizeof err) < 0, "modified data rejected");
    CHECK(sig_verify(data, strlen(data), sig, k, 1, err, sizeof err) < 0 && strstr(err, "not a trusted key"), "unknown key rejected: %s", err);
    char *sig2 = sig_make(data, strlen(data), seed2);
    char *dig = sig2 + strlen(sig2) - 5;            /* change one hex digit of the signature */
    *dig = *dig == '0' ? '1' : '0';
    CHECK(sig_verify(data, strlen(data), sig2, k, 2, err, sizeof err) < 0 && strstr(err, "BAD SIGNATURE"), "bad signature reported: %s", err);
    CHECK(sig_verify(data, strlen(data), "garbage", k, 2, err, sizeof err) < 0, "malformed signature file");
    free(sig); free(sig2); free(sec); free(pub);
    for (int i = 0; i < 2; i++) { free(k[i].file); free(k[i].comment); }
}

static void test_index_db(void) {
    const char *ix = "K36-Index: 1\nSerial: 7\nDate: 100\n\n"
                     "Package: a\nVersion: 1\nArchitecture: x86_64\nFilename: a_1.k36pkg\nSize: 10\nSHA256: "
                     "0000000000000000000000000000000000000000000000000000000000000000\n";
    struct index x;
    char err[300];
    CHECK(index_parse(ix, &x, 0, err, sizeof err) == 0 && x.serial == 7 && x.n == 1 && x.pkgs[0].size == 10, "index parse: %s", err);
    index_free(&x);
    char *evil = xasprintf("%s", ix);
    char *fn = strstr(evil, "a_1.k36pkg");
    memcpy(fn, "../../x.k", 9);
    CHECK(index_parse(evil, &x, 0, err, sizeof err) < 0, "unsafe Filename refused");
    free(evil);
    CHECK(index_parse("Package: a\n", &x, 0, err, sizeof err) < 0, "missing header refused");
    /* database round trip */
    const char *dbt = "Package: z\nVersion: 2:1.0-3\nStatus: unconfigured\nReason: auto\nFiles:\n"
                      " d 0755 0 0 0 - /a\n f 4755 0 0 3 0101010101010101010101010101010101010101010101010101010101010101 /a/x\\sy\n"
                      " c 0600 1 2 3 0202020202020202020202020202020202020202020202020202020202020202 /a/conf\n"
                      " l 0777 0 0 0 - /a/l target\\swith\\sspace\n";
    struct db d;
    CHECK(db_parse(dbt, &d, err, sizeof err) == 0, "db parse: %s", err);
    CHECK(d.n == 1 && d.pkgs[0].nfiles == 4 && !d.pkgs[0].manual && d.pkgs[0].unconfigured &&
          !strcmp(d.pkgs[0].files[1].path, "/a/x y") && d.pkgs[0].files[2].conffile &&
          !strcmp(d.pkgs[0].files[3].target, "target with space"), "db fields");
    struct buf b = { 0 };
    db_serialize(&d, &b);
    struct db d2;
    CHECK(db_parse(buf_cstr(&b), &d2, err, sizeof err) == 0 && d2.pkgs[0].nfiles == 4 &&
          !strcmp(d2.pkgs[0].files[3].target, "target with space") && d2.pkgs[0].files[1].mode == 04755, "db round trip");
    buf_free(&b);
    db_free(&d);
    db_free(&d2);
}

/* ---- solver ---------------------------------------------------------------------------------- */
static struct pkginfo mk(const char *ctl, int source) {
    struct stanza *s;
    size_t n;
    int line;
    stanzas_parse(ctl, &s, &n, &line);
    struct pkginfo p;
    memset(&p, 0, sizeof p);
    p.ctl = s[0];
    free(s);
    char err[200];
    if (pkginfo_from_ctl(&p, err, sizeof err) < 0) printf("bad test control: %s\n", err);
    p.source = source;
    p.manual = 1;
    return p;
}

static int act_of(const struct plan *pl, const char *name, const char **ver) {
    for (size_t i = 0; i < pl->n; i++)
        if (!strcmp(pl->a[i].name, name)) { if (ver) *ver = pl->a[i].to ? pl->a[i].to->version : 0; return pl->a[i].act; }
    return -1;
}

static void test_solver(void) {
    struct pkginfo av[] = {
        mk("Package: app\nVersion: 2.0\nDepends: lib (>= 1.5), editor\n", 0),
        mk("Package: app\nVersion: 1.0\nDepends: lib\n", 0),
        mk("Package: lib\nVersion: 1.0\n", 0),
        mk("Package: lib\nVersion: 1.6\n", 1),
        mk("Package: lib\nVersion: 1.6\n", 0),          /* same version in a later source */
        mk("Package: vi\nVersion: 1\nProvides: editor\nConflicts: emacs\n", 0),
        mk("Package: emacs\nVersion: 1\nProvides: editor\n", 0),
        mk("Package: old\nVersion: 1\nDepends: lib (<< 1.5)\n", 0),
        mk("Package: x\nVersion: 1\nDepends: nothere\n", 0),
        mk("Package: y\nVersion: 1\nDepends: app\n", 0),
        mk("Package: c1\nVersion: 1\nConflicts: c2 (<< 2)\n", 0),
        mk("Package: c2\nVersion: 1\n", 0),
        mk("Package: c2\nVersion: 2\n", 0),
    };
    size_t na = sizeof av / sizeof av[0];
    struct db db = { 0, 0 };
    struct solver_req req;
    struct plan pl;
    struct buf err = { 0 };
    const char *v;

    memset(&req, 0, sizeof req);
    sl_add(&req.install, "app");
    CHECK(solve(&db, av, na, &req, &pl, &err) == 0, "install app: %s", buf_cstr(&err));
    CHECK(act_of(&pl, "app", &v) == ACT_INSTALL && !strcmp(v, "2.0"), "app 2.0 chosen");
    CHECK(act_of(&pl, "lib", &v) == ACT_INSTALL && !strcmp(v, "1.6"), "lib 1.6 pulled in");
    CHECK(act_of(&pl, "emacs", 0) == ACT_INSTALL && act_of(&pl, "vi", 0) == -1, "virtual 'editor': first provider by name (emacs)");
    for (size_t i = 0; i < pl.n; i++) if (!strcmp(pl.a[i].name, "lib")) CHECK(pl.a[i].to->source == 1 && !pl.a[i].manual, "tie: first source wins; marked auto");
    plan_free(&pl);
    sl_free(&req.install);

    /* installed: app 1.0, lib 1.0 -> upgrade */
    db.pkgs = xcalloc(3, sizeof *db.pkgs);
    db.pkgs[db.n++] = mk("Package: app\nVersion: 1.0\nDepends: lib\n", -1);
    db.pkgs[db.n++] = mk("Package: lib\nVersion: 1.0\n", -1);
    db.pkgs[1].manual = 0;
    memset(&req, 0, sizeof req);
    req.upgrade_all = 1;
    CHECK(solve(&db, av, na, &req, &pl, &err) == 0, "upgrade: %s", buf_cstr(&err));
    CHECK(act_of(&pl, "app", 0) == ACT_UPGRADE && act_of(&pl, "lib", &v) == ACT_UPGRADE && !strcmp(v, "1.6") &&
          act_of(&pl, "emacs", 0) == ACT_INSTALL, "upgrade pulls the new dependency");
    plan_free(&pl);

    /* removal cascades to dependents */
    memset(&req, 0, sizeof req);
    sl_add(&req.remove, "lib");
    CHECK(solve(&db, av, na, &req, &pl, &err) == 0, "remove lib: %s", buf_cstr(&err));
    CHECK(act_of(&pl, "lib", 0) == ACT_REMOVE && act_of(&pl, "app", 0) == ACT_REMOVE, "removing lib removes app");
    plan_free(&pl);
    sl_free(&req.remove);

    /* unsatisfiable */
    memset(&req, 0, sizeof req);
    sl_add(&req.install, "x");
    buf_free(&err);
    CHECK(solve(&db, av, na, &req, &pl, &err) < 0 && strstr(buf_cstr(&err), "nothere"), "missing dependency explained: %s", buf_cstr(&err));
    sl_free(&req.install);

    /* a requested package that needs an older lib than the one installed: downgrade */
    memset(&req, 0, sizeof req);
    sl_add(&req.install, "old");
    buf_free(&err);
    struct db db2 = { 0, 0 };
    db2.pkgs = xcalloc(1, sizeof *db2.pkgs);
    db2.pkgs[db2.n++] = mk("Package: lib\nVersion: 1.6\n", -1);
    CHECK(solve(&db2, av, na, &req, &pl, &err) == 0 && act_of(&pl, "lib", &v) == ACT_DOWNGRADE && !strcmp(v, "1.0"), "downgrade to satisfy (<< 1.5): %s", buf_cstr(&err));
    plan_free(&pl);
    sl_free(&req.install);
    db_free(&db2);

    /* conflicts: installing vi removes the installed emacs it conflicts with */
    db2.pkgs = xcalloc(1, sizeof *db2.pkgs);
    db2.n = 0;
    db2.pkgs[db2.n++] = mk("Package: emacs\nVersion: 1\nProvides: editor\n", -1);
    memset(&req, 0, sizeof req);
    sl_add(&req.install, "vi");
    CHECK(solve(&db2, av, na, &req, &pl, &err) == 0 && act_of(&pl, "vi", 0) == ACT_INSTALL && act_of(&pl, "emacs", 0) == ACT_REMOVE,
          "conflict resolved by removing the installed package: %s", buf_cstr(&err));
    plan_free(&pl);
    sl_free(&req.install);
    /* both requested: error */
    memset(&req, 0, sizeof req);
    sl_add(&req.install, "vi");
    sl_add(&req.install, "emacs");
    buf_free(&err);
    CHECK(solve(&db2, av, na, &req, &pl, &err) < 0 && strstr(buf_cstr(&err), "conflicts"), "conflict between requested packages reported: %s", buf_cstr(&err));
    sl_free(&req.install);
    db_free(&db2);
    /* versioned conflict */
    memset(&req, 0, sizeof req);
    sl_add(&req.install, "c1");
    sl_add(&req.install, "c2=1");
    buf_free(&err);
    struct db empty = { 0, 0 };
    CHECK(solve(&empty, av, na, &req, &pl, &err) < 0, "versioned conflict c2 (<< 2) with c2 1");
    sl_free(&req.install);
    memset(&req, 0, sizeof req);
    sl_add(&req.install, "c1");
    sl_add(&req.install, "c2");
    buf_free(&err);
    CHECK(solve(&empty, av, na, &req, &pl, &err) == 0 && act_of(&pl, "c2", &v) == ACT_INSTALL && !strcmp(v, "2"), "c2 2 does not conflict");
    plan_free(&pl);
    sl_free(&req.install);
    /* name=version */
    memset(&req, 0, sizeof req);
    sl_add(&req.install, "app=1.0");
    buf_free(&err);
    CHECK(solve(&empty, av, na, &req, &pl, &err) == 0 && act_of(&pl, "app", &v) == ACT_INSTALL && !strcmp(v, "1.0"), "exact version");
    plan_free(&pl);
    sl_free(&req.install);
    /* virtual package with two providers named directly */
    memset(&req, 0, sizeof req);
    sl_add(&req.install, "editor");
    buf_free(&err);
    CHECK(solve(&empty, av, na, &req, &pl, &err) < 0 && strstr(buf_cstr(&err), "virtual"), "ambiguous virtual package explained");
    sl_free(&req.install);
    buf_free(&err);
    db_free(&db);
    for (size_t i = 0; i < na; i++) pkginfo_free(&av[i]);
}

int main(int argc, char **argv) {
    pkg_progname = "test_pkg";
    if (argc == 3 && !strcmp(argv[1], "--vectors")) return vectors(argv[2]);
    snprintf(tmpdir, sizeof tmpdir, "/tmp/test_pkg.%d", (int)getpid());
    mkdir(tmpdir, 0700);
    test_sha512();
    test_ed25519();
    test_versions();
    test_deps();
    test_base64();
    test_stanzas();
    test_archive();
    test_signatures();
    test_index_db();
    test_solver();
    rm_rf(tmpdir);
    (void)write_text;
    printf("%s: unit tests: %d checks passed, %d failed\n", fails ? "FAIL" : "PASS", passes, fails);
    return fails != 0;
}
