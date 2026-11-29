/* crypt.c - kern36 password hashes ($k36$, PBKDF2-HMAC-SHA256; format in <crypt.h>) and
 * reading a password with echo off. Security-sensitive: every buffer that held a password
 * or a derived key is wiped before returning. */
#include <crypt.h>
#include <sha256.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>
#include <sys/random.h>

#define SALT_BYTES 16
#define ITER_MIN 1000u
#define ITER_MAX 10000000u

static const char hexd[] = "0123456789abcdef";

static int unhex(const char *s, uint8_t *out, size_t n) {
    for (size_t i = 0; i < n; i++) {
        int v = 0;
        for (int k = 0; k < 2; k++) {
            char c = s[2 * i + k];
            int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
            if (d < 0) return -1;
            v = v * 16 + d;
        }
        out[i] = (uint8_t)v;
    }
    return 0;
}

static void tohex(const uint8_t *in, size_t n, char *out) {
    for (size_t i = 0; i < n; i++) { out[2 * i] = hexd[in[i] >> 4]; out[2 * i + 1] = hexd[in[i] & 15]; }
    out[2 * n] = 0;
}

/* Parse "$k36$ITER$SALT$..." -> iterations and salt bytes. 0 or -1. */
static int parse_setting(const char *s, uint32_t *iter, uint8_t salt[SALT_BYTES]) {
    if (!s || strncmp(s, CRYPT_K36_PREFIX, 5)) return -1;
    s += 5;
    uint32_t it = 0;
    int digits = 0;
    while (*s >= '0' && *s <= '9' && digits < 9) { it = it * 10 + (uint32_t)(*s++ - '0'); digits++; }
    if (!digits || *s++ != '$' || it < ITER_MIN || it > ITER_MAX) return -1;
    if (strnlen(s, 2 * SALT_BYTES + 1) < 2 * SALT_BYTES || s[2 * SALT_BYTES] != '$') return -1;
    if (unhex(s, salt, SALT_BYTES) < 0) return -1;
    *iter = it;
    return 0;
}

static int build(const char *key, uint32_t iter, const uint8_t salt[SALT_BYTES], char *out, size_t cap) {
    uint8_t dk[32];
    char sh[2 * SALT_BYTES + 1], hh[65];
    pbkdf2_sha256(key, strlen(key), salt, SALT_BYTES, iter, dk, sizeof dk);
    tohex(salt, SALT_BYTES, sh);
    tohex(dk, sizeof dk, hh);
    int n = snprintf(out, cap, "%s%u$%s$%s", CRYPT_K36_PREFIX, iter, sh, hh);
    explicit_bzero(dk, sizeof dk);
    explicit_bzero(hh, sizeof hh);
    if (n < 0 || (size_t)n >= cap) { errno = ERANGE; return -1; }
    return 0;
}

char *crypt(const char *key, const char *setting) {
    static char out[CRYPT_K36_MAX];
    uint32_t iter;
    uint8_t salt[SALT_BYTES];
    if (!key || parse_setting(setting, &iter, salt) < 0) { errno = EINVAL; return NULL; }
    if (build(key, iter, salt, out, sizeof out) < 0) return NULL;
    return out;
}

int crypt_make(const char *key, char *out, size_t cap) {
    uint8_t salt[SALT_BYTES];
    size_t got = 0;
    while (got < sizeof salt) {
        ssize_t n = getrandom(salt + got, sizeof salt - got, 0);
        if (n < 0) { if (errno == EINTR) continue; return -1; }
        got += (size_t)n;
    }
    return build(key, CRYPT_K36_ITERATIONS, salt, out, cap);
}

int crypt_verify(const char *key, const char *hash) {
    uint32_t iter;
    uint8_t salt[SALT_BYTES];
    char cand[CRYPT_K36_MAX];
    if (!key || !hash || parse_setting(hash, &iter, salt) < 0) return 0;   /* locked / bad */
    if (build(key, iter, salt, cand, sizeof cand) < 0) return 0;
    size_t n = strlen(cand);
    if (strnlen(hash, CRYPT_K36_MAX) != n) { explicit_bzero(cand, sizeof cand); return 0; }
    unsigned diff = 0;
    for (size_t i = 0; i < n; i++) diff |= (unsigned)(uint8_t)(cand[i] ^ hash[i]);  /* no early exit */
    explicit_bzero(cand, sizeof cand);
    return diff == 0;
}

/* ---- reading a password -------------------------------------------------------------- */

static volatile sig_atomic_t caught;
static void on_sig(int s) { caught = s; }

char *getpass_tty(const char *prompt, char *buf, size_t cap) {
    if (!buf || cap < 2) { errno = EINVAL; return NULL; }
    int fd = open("/dev/tty", O_RDWR | O_CLOEXEC | O_NOCTTY), own = fd >= 0;
    int in = own ? fd : 0, out = own ? fd : 2;
    struct termios old, t;
    int have_tty = tcgetattr(in, &old) == 0;
    static const int sigs[] = { SIGINT, SIGQUIT, SIGTERM, SIGHUP, SIGTSTP };
    struct sigaction sa, saved[5];
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sig;              /* no SA_RESTART: read() returns EINTR */
    caught = 0;
    for (int i = 0; i < 5; i++) sigaction(sigs[i], &sa, &saved[i]);
    if (have_tty) {
        t = old;
        t.c_lflag &= ~(tcflag_t)(ECHO | ECHOE | ECHOK | ECHONL);
        t.c_lflag |= ICANON;
        tcsetattr(in, TCSAFLUSH, &t);
    }
    if (prompt && write(out, prompt, strlen(prompt)) < 0) {}
    size_t n = 0;
    int ok = 0;
    for (;;) {
        char c;
        ssize_t r = read(in, &c, 1);
        if (r < 0 && errno == EINTR && !caught) continue;
        if (r <= 0) break;                       /* EOF, error or a signal */
        if (c == '\n' || c == '\r') { ok = 1; break; }
        if (n < cap - 1) buf[n++] = c;
    }
    buf[n] = 0;
    if (have_tty) {
        tcsetattr(in, TCSAFLUSH, &old);
        if (write(out, "\n", 1) < 0) {}
    }
    for (int i = 0; i < 5; i++) sigaction(sigs[i], &saved[i], NULL);
    if (own) close(fd);
    if (caught) {
        explicit_bzero(buf, cap);
        raise(caught);
        errno = EINTR;
        return NULL;
    }
    if (!ok && n == 0) { explicit_bzero(buf, cap); return NULL; }
    return buf;
}
