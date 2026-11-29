/* sign.c - key files and detached signatures.
 *
 * Public key file (/etc/pkg/keys/NAME.pub, one line):
 *     k36-ed25519-public <64 hex digits> <comment>
 * Secret key file (kept by the repository maintainer, mode 0600):
 *     k36-ed25519-secret <64 hex digits of the 32-byte seed> <comment>
 * Key id: the first 8 bytes of SHA-256(public key), as 16 hex digits.
 *
 * Signature file (INDEX.sig, next to INDEX):
 *     k36-signature 1
 *     key-id <16 hex digits>
 *     ed25519 <128 hex digits>
 * The signed message is the 8 bytes "K36SIG1\0" followed by the exact bytes of INDEX
 * (the prefix keeps a signature over an index from being valid for any other purpose). */
#include "pkgcore.h"
#include "ed25519.h"
#include <sha256.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/random.h>

static const char SIG_PREFIX[8] = "K36SIG1";   /* 7 chars + NUL */

int key_generate(uint8_t seed[32]) {
#ifdef __APPLE__
    return getentropy(seed, 32);    /* host tools on macOS: no getrandom there */
#else
    size_t got = 0;
    while (got < 32) {
        ssize_t n = getrandom(seed + got, 32 - got, 0);
        if (n < 0) { if (errno == EINTR) continue; return -1; }
        got += (size_t)n;
    }
    return 0;
#endif
}

void key_id(const uint8_t pub[32], char out[17]) {
    uint8_t h[32];
    sha256(pub, 32, h);
    hex_encode(out, h, 8);
}

char *key_public_line(const uint8_t pub[32], const char *comment) {
    char hex[65];
    hex_encode(hex, pub, 32);
    return xasprintf("k36-ed25519-public %s %s\n", hex, comment && *comment ? comment : "-");
}

/* "<tag> <hex> <comment>" -> 32 bytes. */
static int parse_key_line(const char *path, const char *tag, uint8_t out[32], char **comment,
                          char *err, size_t errlen) {
    char *text;
    if (read_file(path, &text, 0) < 0) { snprintf(err, errlen, "%s: %s", path, strerror(errno)); return -1; }
    char *save = 0;
    char *t = strtok_r(text, " \t\n", &save);
    char *h = t ? strtok_r(0, " \t\n", &save) : 0;
    char *c = h ? strtok_r(0, "\n", &save) : 0;
    int r = -1;
    if (!t || strcmp(t, tag)) snprintf(err, errlen, "%s: not a %s key file", path, tag);
    else if (!h || hex_decode(out, 32, h) < 0) snprintf(err, errlen, "%s: bad key (need 64 hex digits)", path);
    else {
        r = 0;
        if (comment) *comment = xstrdup(c ? str_trim(c) : "");
    }
    explicit_bzero(text, strlen(text));
    free(text);
    return r;
}

int key_read_public(const char *path, struct pubkey *k, char *err, size_t errlen) {
    memset(k, 0, sizeof *k);
    if (parse_key_line(path, "k36-ed25519-public", k->key, &k->comment, err, errlen) < 0) return -1;
    key_id(k->key, k->id);
    k->file = xstrdup(path);
    return 0;
}

int key_read_secret(const char *path, uint8_t seed[32], char *err, size_t errlen) {
    return parse_key_line(path, "k36-ed25519-secret", seed, 0, err, errlen);
}

int key_write_pair(const char *secpath, const char *pubpath, const uint8_t seed[32], const char *comment) {
    uint8_t pub[32];
    char hex[65];
    ed25519_public_key(pub, seed);
    hex_encode(hex, seed, 32);
    char *sec = xasprintf("k36-ed25519-secret %s %s\n", hex, comment && *comment ? comment : "-");
    explicit_bzero(hex, sizeof hex);
    int fd = open(secpath, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) { explicit_bzero(sec, strlen(sec)); free(sec); return -1; }
    int r = write_all(fd, sec, strlen(sec));
    if (r == 0) r = fsync(fd);
    close(fd);
    explicit_bzero(sec, strlen(sec));
    free(sec);
    if (r < 0) return -1;
    char *pl = key_public_line(pub, comment);
    r = write_file_atomic(pubpath, pl, strlen(pl), 0644);
    free(pl);
    return r;
}

static void *signed_message(const void *data, size_t len) {
    uint8_t *m = xmalloc(len + 8);
    memcpy(m, SIG_PREFIX, 8);
    memcpy(m + 8, data, len);
    return m;
}

char *sig_make(const void *data, size_t len, const uint8_t seed[32]) {
    uint8_t pub[32], sig[64];
    char id[17], hex[129];
    ed25519_public_key(pub, seed);
    key_id(pub, id);
    void *m = signed_message(data, len);
    ed25519_sign(sig, m, len + 8, seed, pub);
    free(m);
    hex_encode(hex, sig, 64);
    return xasprintf("k36-signature 1\nkey-id %s\ned25519 %s\n", id, hex);
}

int sig_verify(const void *data, size_t len, const char *sigtext, const struct pubkey *keys,
               size_t nkeys, char *err, size_t errlen) {
    char *t = xstrdup(sigtext), *save = 0;
    char id[17] = "";
    uint8_t sig[64];
    int have_sig = 0, have_hdr = 0;
    for (char *l = strtok_r(t, "\n", &save); l; l = strtok_r(0, "\n", &save)) {
        l = str_trim(l);
        if (!strcmp(l, "k36-signature 1")) have_hdr = 1;
        else if (str_starts(l, "key-id ") && strlen(l + 7) == 16) memcpy(id, l + 7, 17);
        else if (str_starts(l, "ed25519 ") && hex_decode(sig, 64, l + 8) == 0) have_sig = 1;
    }
    free(t);
    if (!have_hdr || !have_sig || !id[0]) { snprintf(err, errlen, "malformed signature file"); return -1; }
    void *m = signed_message(data, len);
    int found = -1;
    for (size_t i = 0; i < nkeys; i++) {
        if (strcmp(keys[i].id, id)) continue;
        found = (int)i;
        if (ed25519_verify(sig, m, len + 8, keys[i].key)) { free(m); return (int)i; }
    }
    free(m);
    if (found < 0) snprintf(err, errlen, "signed with key %s, which is not a trusted key (see /etc/pkg/keys)", id);
    else snprintf(err, errlen, "BAD SIGNATURE from key %s (%s): the index was modified or corrupted", id, keys[found].file);
    return -1;
}
