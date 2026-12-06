/* hc_conn.c - TCP connections and the TLS layer (BearSSL) for kern36's wget and curl.
 *
 * Security decisions, in one place:
 *  - certificates are validated by default (br_x509_minimal: chain up to a trust anchor,
 *    signatures, validity dates, key usage, and the server name against the subjectAltName /
 *    common name). The trust anchors are the built-in Mozilla CA set (cacerts.c), or only
 *    those of hc_opt.cafile when it is given;
 *  - SNI is always sent (the host name of the URL);
 *  - TLS 1.2 only. BearSSL has no TLS 1.3; 1.0 and 1.1 are obsolete (RFC 8996) and are off;
 *  - the random generator is seeded with 32 bytes from getrandom() (system call 318);
 *  - the validation time is the system clock (CLOCK_REALTIME): a wrong clock makes valid
 *    certificates look expired or not yet valid;
 *  - "insecure" mode still decodes the server's key (so the handshake works) but accepts any
 *    certificate; the error that validation would have given is kept for a warning. */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <bearssl.h>

#include "hc.h"

struct hc_opts hc_opt;
int64_t hc_t_connect, hc_t_appconnect;

static int sock = -1;
static int use_tls;
static int io_timeout, io_eof, io_errno;
static char peer[64];
static char tls_info[160];
static char insecure_note[160];

static br_ssl_client_context sc;
static br_x509_minimal_context xc;
static unsigned char iobuf[BR_SSL_BUFSIZE_BIDI];
static br_sslio_context ioc;

static br_x509_trust_anchor *file_anchors;
static int file_anchors_num = -1;            /* -1: not loaded yet */

int64_t hc_now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* Milliseconds to wait now: the smaller of the idle timeout and what is left before the
 * deadline; -1 = forever, 0 = the deadline has passed. */
static int wait_ms(void) {
    int64_t w = hc_opt.idle_timeout_ms > 0 ? hc_opt.idle_timeout_ms : -1;
    if (hc_opt.deadline_ms > 0) {
        int64_t left = hc_opt.deadline_ms - hc_now_ms();
        if (left < 0) left = 0;
        if (w < 0 || left < w) w = left;
    }
    return (int)w;
}

const char *hc_peer_addr(void) { return peer; }
const char *hc_tls_info(void) { return tls_info; }
const char *hc_insecure_note(void) { return insecure_note; }

int hc_weak_random(void) {
    unsigned a = 1, b, c, d;
    __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "=c"(c), "=d"(d) : "c"(0));
    return !((c >> 30) & 1);         /* CPUID.1:ECX.RDRAND[bit 30] - what the kernel tests */
}

/* ---- plain TCP ------------------------------------------------------------------------- */

static int tcp_connect(const struct hc_url *u) {
    struct addrinfo hints, *ai, *a;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (hc_opt.info) {
        char m[300];
        snprintf(m, sizeof m, "Resolving %s...", u->host);
        hc_opt.info(m);
    }
    int g = getaddrinfo(u->host, u->port, &hints, &ai);
    if (g) {
        snprintf(hc_errmsg, sizeof hc_errmsg, "Could not resolve host: %s (%s)", u->host, gai_strerror(g));
        return HC_EDNS;
    }
    int err = 0, code = HC_ECONNECT;
    for (a = ai; a; a = a->ai_next) {
        struct sockaddr_in *sin = (struct sockaddr_in *)a->ai_addr;
        inet_ntop(AF_INET, &sin->sin_addr, peer, sizeof peer);
        if (hc_opt.info) {
            char m[400];
            snprintf(m, sizeof m, "Connecting to %s (%s) port %s...", u->host, peer, u->port);
            hc_opt.info(m);
        }
        int w = wait_ms();
        if (w == 0) { err = ETIMEDOUT; code = HC_ETIMEOUT; break; }
        sock = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (sock < 0) { err = errno; continue; }
        if (w > 0) {             /* kern36 (like Linux) times out a blocking connect with this */
            struct timeval tv = { w / 1000, (w % 1000) * 1000 };
            setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        }
        if (connect(sock, a->ai_addr, a->ai_addrlen) == 0) {
            struct timeval tv0 = { 0, 0 };
            setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv0, sizeof tv0);
            break;
        }
        err = errno;
        if (err == EINPROGRESS || err == EAGAIN) err = ETIMEDOUT;
        code = err == ETIMEDOUT ? HC_ETIMEOUT : HC_ECONNECT;
        close(sock);
        sock = -1;
    }
    freeaddrinfo(ai);
    if (sock < 0) {
        if (code == HC_ETIMEOUT)
            snprintf(hc_errmsg, sizeof hc_errmsg, "Connection to %s (%s) port %s timed out", u->host, peer, u->port);
        else
            snprintf(hc_errmsg, sizeof hc_errmsg, "Failed to connect to %s (%s) port %s: %s", u->host, peer,
                     u->port, strerror(err));
        return code;
    }
    return HC_OK;
}

/* Raw socket I/O with the timeouts; used directly for http:// and under BearSSL for https://. */
static int raw_read(void *ctx, unsigned char *buf, size_t len) {
    (void)ctx;
    for (;;) {
        struct pollfd p = { sock, POLLIN, 0 };
        int r = poll(&p, 1, wait_ms());
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) { io_errno = errno; return -1; }
        if (r == 0) { io_timeout = 1; return -1; }
        ssize_t n = read(sock, buf, len);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { io_errno = errno; return -1; }
        if (n == 0) { io_eof = 1; return -1; }       /* BearSSL wants -1 for end of stream */
        return (int)n;
    }
}

static int raw_write(void *ctx, const unsigned char *buf, size_t len) {
    (void)ctx;
    for (;;) {
        struct pollfd p = { sock, POLLOUT, 0 };
        int r = poll(&p, 1, wait_ms());
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) { io_errno = errno; return -1; }
        if (r == 0) { io_timeout = 1; return -1; }
        ssize_t n = send(sock, buf, len, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { io_errno = errno; return -1; }
        return (int)n;
    }
}

/* ---- certificate checking --------------------------------------------------------------- */

static const char *x509_reason(int err) {
    switch (err) {
    case BR_ERR_X509_EXPIRED:
        return "certificate has expired or is not yet valid";
    case BR_ERR_X509_BAD_SERVER_NAME:
        return "certificate is not valid for this host name";
    case BR_ERR_X509_NOT_TRUSTED:
        return "certificate is not signed by a trusted CA (unable to get local issuer certificate)";
    case BR_ERR_X509_NOT_CA:
        return "an issuer in the chain is not a CA";
    case BR_ERR_X509_BAD_SIGNATURE:
        return "certificate signature does not verify";
    case BR_ERR_X509_WEAK_PUBLIC_KEY:
        return "certificate key is too weak";
    case BR_ERR_X509_FORBIDDEN_KEY_USAGE:
        return "certificate key usage does not allow this use";
    case BR_ERR_X509_CRITICAL_EXTENSION:
        return "certificate has an unsupported critical extension";
    case BR_ERR_X509_EMPTY_CHAIN:
        return "server sent no certificate";
    case BR_ERR_X509_DN_MISMATCH:
        return "certificate chain is out of order (issuer/subject mismatch)";
    case BR_ERR_X509_UNSUPPORTED:
    case BR_ERR_X509_WRONG_KEY_TYPE:
        return "certificate uses an unsupported algorithm";
    case BR_ERR_X509_TIME_UNKNOWN:
        return "the current time is unknown";
    default:
        return "certificate could not be decoded";
    }
}

/* Insecure mode: a br_x509_class that runs the real validator only to remember its verdict,
 * and takes the server key from the first certificate whatever the verdict. */
struct insecure_x509 {
    const br_x509_class *vtable;
    br_x509_minimal_context *inner;
    br_x509_decoder_context dec;
    int ncert, verdict;
};
static struct insecure_x509 ix;

static void ix_start_chain(const br_x509_class **ctx, const char *server_name) {
    struct insecure_x509 *x = (struct insecure_x509 *)(void *)ctx;
    x->ncert = 0;
    x->verdict = 0;
    x->inner->vtable->start_chain(&x->inner->vtable, server_name);
}
static void ix_start_cert(const br_x509_class **ctx, uint32_t length) {
    struct insecure_x509 *x = (struct insecure_x509 *)(void *)ctx;
    if (x->ncert == 0) br_x509_decoder_init(&x->dec, 0, 0);
    x->inner->vtable->start_cert(&x->inner->vtable, length);
}
static void ix_append(const br_x509_class **ctx, const unsigned char *buf, size_t len) {
    struct insecure_x509 *x = (struct insecure_x509 *)(void *)ctx;
    if (x->ncert == 0) br_x509_decoder_push(&x->dec, buf, len);
    x->inner->vtable->append(&x->inner->vtable, buf, len);
}
static void ix_end_cert(const br_x509_class **ctx) {
    struct insecure_x509 *x = (struct insecure_x509 *)(void *)ctx;
    x->ncert++;
    x->inner->vtable->end_cert(&x->inner->vtable);
}
static unsigned ix_end_chain(const br_x509_class **ctx) {
    struct insecure_x509 *x = (struct insecure_x509 *)(void *)ctx;
    x->verdict = (int)x->inner->vtable->end_chain(&x->inner->vtable);
    return br_x509_decoder_get_pkey(&x->dec) ? 0 : BR_ERR_X509_EMPTY_CHAIN;
}
static const br_x509_pkey *ix_get_pkey(const br_x509_class *const *ctx, unsigned *usages) {
    struct insecure_x509 *x = (struct insecure_x509 *)(void *)ctx;
    if (usages) *usages = BR_KEYTYPE_KEYX | BR_KEYTYPE_SIGN;
    return br_x509_decoder_get_pkey(&x->dec);
}
static const br_x509_class ix_vtable = {
    sizeof(struct insecure_x509), ix_start_chain, ix_start_cert, ix_append, ix_end_cert,
    ix_end_chain, ix_get_pkey,
};

/* ---- trust anchors ----------------------------------------------------------------------- */

static int load_cafile(void) {
    if (file_anchors_num >= 0) return HC_OK;
    int fd = open(hc_opt.cafile, O_RDONLY | O_CLOEXEC);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) < 0) {
        snprintf(hc_errmsg, sizeof hc_errmsg, "error setting certificate file: %s: %s", hc_opt.cafile, strerror(errno));
        if (fd >= 0) close(fd);
        return HC_ECAFILE;
    }
    if (st.st_size > 16 * 1024 * 1024 || !S_ISREG(st.st_mode)) {
        snprintf(hc_errmsg, sizeof hc_errmsg, "error setting certificate file: %s: not a regular file of at most 16 MiB",
                 hc_opt.cafile);
        close(fd);
        return HC_ECAFILE;
    }
    unsigned char *buf = malloc((size_t)st.st_size + 1);
    size_t got = 0;
    while (buf && got < (size_t)st.st_size) {
        ssize_t r = read(fd, buf + got, (size_t)st.st_size - got);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        got += (size_t)r;
    }
    close(fd);
    if (!buf) { snprintf(hc_errmsg, sizeof hc_errmsg, "out of memory"); return HC_ENOMEM; }
    int bad = 0;
    int n = hc_anchors_from_pem(buf, got, &file_anchors, &bad);
    free(buf);
    if (n <= 0) {
        snprintf(hc_errmsg, sizeof hc_errmsg, "error setting certificate file: %s: %s", hc_opt.cafile,
                 n < 0 ? "malformed PEM file" : "no usable CERTIFICATE in it");
        return HC_ECAFILE;
    }
    file_anchors_num = n;
    return HC_OK;
}

/* ---- TLS -------------------------------------------------------------------------------- */

static const struct { uint16_t id; const char *name; } suites[] = {
    { BR_TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256, "ECDHE-ECDSA-CHACHA20-POLY1305" },
    { BR_TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256, "ECDHE-RSA-CHACHA20-POLY1305" },
    { BR_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256, "ECDHE-ECDSA-AES128-GCM-SHA256" },
    { BR_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256, "ECDHE-RSA-AES128-GCM-SHA256" },
    { BR_TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384, "ECDHE-ECDSA-AES256-GCM-SHA384" },
    { BR_TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384, "ECDHE-RSA-AES256-GCM-SHA384" },
    { BR_TLS_ECDHE_RSA_WITH_AES_128_CBC_SHA256, "ECDHE-RSA-AES128-SHA256" },
    { BR_TLS_ECDHE_RSA_WITH_AES_256_CBC_SHA384, "ECDHE-RSA-AES256-SHA384" },
    { BR_TLS_RSA_WITH_AES_128_GCM_SHA256, "AES128-GCM-SHA256" },
    { BR_TLS_RSA_WITH_AES_256_GCM_SHA384, "AES256-GCM-SHA384" },
    { BR_TLS_RSA_WITH_AES_128_CBC_SHA, "AES128-SHA" },
    { BR_TLS_RSA_WITH_AES_256_CBC_SHA, "AES256-SHA" },
};

static int tls_fail(const struct hc_url *u) {
    int e = br_ssl_engine_last_error(&sc.eng);
    if (e == BR_ERR_IO || e == BR_ERR_OK) {
        if (io_timeout) {
            snprintf(hc_errmsg, sizeof hc_errmsg, "TLS handshake with %s timed out", u->host);
            return HC_ETIMEOUT;
        }
        snprintf(hc_errmsg, sizeof hc_errmsg, "TLS handshake with %s failed: %s", u->host,
                 io_eof ? "the server closed the connection" : strerror(io_errno));
        return HC_ETLS;
    }
    if (e >= BR_ERR_X509_OK && e < BR_ERR_X509_OK + 64) {
        if (e == BR_ERR_X509_EXPIRED) {
            time_t now = time(NULL);
            struct tm tm;
            char d[40];
            gmtime_r(&now, &tm);
            strftime(d, sizeof d, "%Y-%m-%d %H:%M:%S UTC", &tm);
            snprintf(hc_errmsg, sizeof hc_errmsg,
                     "SSL certificate problem: %s (system clock: %s; if that is wrong, set it with date)",
                     x509_reason(e), d);
        } else {
            snprintf(hc_errmsg, sizeof hc_errmsg, "SSL certificate problem: %s (%s)", x509_reason(e), u->host);
        }
        return HC_EVERIFY;
    }
    if (e >= BR_ERR_RECV_FATAL_ALERT && e < BR_ERR_RECV_FATAL_ALERT + 256) {
        int alert = e - BR_ERR_RECV_FATAL_ALERT;
        snprintf(hc_errmsg, sizeof hc_errmsg, "TLS alert %d from %s%s", alert, u->host,
                 alert == 40 || alert == 70 || alert == 71
                     ? " (handshake failure: the server probably wants TLS 1.3 or a cipher BearSSL lacks)"
                     : "");
        return HC_ETLS;
    }
    const char *what = e == BR_ERR_UNSUPPORTED_VERSION ? "the server does not offer TLS 1.2"
                     : e == BR_ERR_BAD_CIPHER_SUITE ? "no common cipher suite"
                     : e == BR_ERR_BAD_SIGNATURE ? "bad server signature"
                     : e == BR_ERR_NO_RANDOM ? "no random seed"
                     : "protocol error";
    snprintf(hc_errmsg, sizeof hc_errmsg, "TLS error with %s: %s (BearSSL error %d)", u->host, what, e);
    return HC_ETLS;
}

static int tls_start(const struct hc_url *u) {
    const br_x509_trust_anchor *tas = hc_builtin_anchors;
    size_t ntas = hc_builtin_anchors_num;
    if (hc_opt.cafile) {
        int r = load_cafile();
        if (r) return r;
        tas = file_anchors;
        ntas = (size_t)file_anchors_num;
    }
    br_ssl_client_init_full(&sc, &xc, tas, ntas);
    br_ssl_engine_set_versions(&sc.eng, BR_TLS12, BR_TLS12);
    br_ssl_engine_set_buffer(&sc.eng, iobuf, sizeof iobuf, 1);

    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    /* days since 1 January of year 0 (proleptic Gregorian): 719528 days to 1970-01-01 */
    br_x509_minimal_set_time(&xc, (uint32_t)(now.tv_sec / 86400 + 719528), (uint32_t)(now.tv_sec % 86400));

    if (hc_opt.insecure) {
        ix.vtable = &ix_vtable;
        ix.inner = &xc;
        br_ssl_engine_set_x509(&sc.eng, &ix.vtable);
    }

    unsigned char seed[32];
    size_t got = 0;
    while (got < sizeof seed) {
        ssize_t r = getrandom(seed + got, sizeof seed - got, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) {
            snprintf(hc_errmsg, sizeof hc_errmsg, "getrandom failed: %s", strerror(errno));
            return HC_ETLS;
        }
        got += (size_t)r;
    }
    br_ssl_engine_inject_entropy(&sc.eng, seed, sizeof seed);
    memset(seed, 0, sizeof seed);

    if (!br_ssl_client_reset(&sc, u->host, 0)) return tls_fail(u);
    br_sslio_init(&ioc, &sc.eng, raw_read, NULL, raw_write, NULL);
    if (hc_opt.info) {
        char m[300];
        snprintf(m, sizeof m, "TLS handshake with %s...", u->host);
        hc_opt.info(m);
    }
    int64_t t0 = hc_now_ms();
    if (br_sslio_flush(&ioc) < 0) return tls_fail(u);        /* runs the whole handshake */
    int64_t hs_ms = hc_now_ms() - t0;

    br_ssl_session_parameters sp;
    br_ssl_engine_get_session_parameters(&sc.eng, &sp);
    const char *cs = "?";
    for (size_t i = 0; i < sizeof suites / sizeof suites[0]; i++)
        if (suites[i].id == sp.cipher_suite) cs = suites[i].name;
    snprintf(tls_info, sizeof tls_info, "TLSv1.2 / %s (0x%04x), handshake %lld ms", cs, sp.cipher_suite,
             (long long)hs_ms);
    if (hc_opt.insecure && ix.verdict)
        snprintf(insecure_note, sizeof insecure_note, "%s", x509_reason(ix.verdict));
    return HC_OK;
}

int hc_connect(const struct hc_url *u) {
    io_timeout = io_eof = io_errno = 0;
    tls_info[0] = insecure_note[0] = 0;
    use_tls = u->https;
    hc_t_connect = hc_t_appconnect = 0;
    int r = tcp_connect(u);
    if (r) return r;
    hc_t_connect = hc_now_ms();
    if (use_tls && (r = tls_start(u)) != HC_OK) {
        hc_close();
        return r;
    }
    if (use_tls) hc_t_appconnect = hc_now_ms();
    return HC_OK;
}

static int io_error(int sending) {
    if (io_timeout) {
        snprintf(hc_errmsg, sizeof hc_errmsg, "Operation timed out");
        return HC_ETIMEOUT;
    }
    if (use_tls) {
        int e = br_ssl_engine_last_error(&sc.eng);
        if (e != BR_ERR_IO && e != BR_ERR_OK) {
            snprintf(hc_errmsg, sizeof hc_errmsg, "TLS error %d while %s", e, sending ? "sending" : "receiving");
            return HC_ETLS;
        }
    }
    snprintf(hc_errmsg, sizeof hc_errmsg, "%s failure: %s", sending ? "Send" : "Receive",
             io_errno ? strerror(io_errno) : "connection closed");
    return sending ? HC_ESEND : HC_ERECV;
}

int hc_send(const void *buf, size_t n) {
    if (use_tls) {
        if (br_sslio_write_all(&ioc, buf, n) < 0 || br_sslio_flush(&ioc) < 0) return io_error(1);
        return HC_OK;
    }
    const unsigned char *p = buf;
    while (n) {
        int w = raw_write(NULL, p, n);
        if (w < 0) return io_error(1);
        p += w;
        n -= (size_t)w;
    }
    return HC_OK;
}

ssize_t hc_recv(void *buf, size_t n) {
    if (n > 65536) n = 65536;
    if (!use_tls) {
        int r = raw_read(NULL, buf, n);
        if (r >= 0) return r;
        if (io_eof) return 0;
        return -io_error(0);
    }
    int r = br_sslio_read(&ioc, buf, n);
    if (r > 0) return r;
    /* End of stream: a close_notify (clean), or the server just closed the TCP connection
     * (many servers do; the HTTP framing decides whether data is missing). */
    if (br_ssl_engine_current_state(&sc.eng) == BR_SSL_CLOSED &&
        (br_ssl_engine_last_error(&sc.eng) == BR_ERR_OK || (io_eof && !io_timeout && !io_errno)))
        return 0;
    return -io_error(0);
}

void hc_close(void) {
    if (sock >= 0) close(sock);
    sock = -1;
}
