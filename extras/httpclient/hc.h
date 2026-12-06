/* hc.h - the small HTTP/1.1 + TLS client shared by kern36's wget and curl (extras).
 *
 * One request per connection ("Connection: close"), IPv4 only (like the rest of kern36),
 * http:// and https:// URLs. TLS is BearSSL (third_party/bearssl): TLS 1.2 only, server
 * certificates checked against the built-in Mozilla CA set (cacerts.c) or a PEM file, with
 * host-name check and SNI. Randomness from getrandom(), time from CLOCK_REALTIME.
 *
 * Every function that can fail returns one of the HC_E* codes below and leaves a one-line
 * description in hc_errmsg; each program maps the codes to its own exit statuses. */
#ifndef HC_H
#define HC_H
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include <bearssl.h>

enum {
    HC_OK = 0,
    HC_EURL,        /* malformed URL */
    HC_EPROTO_URL,  /* scheme other than http/https */
    HC_EDNS,        /* host name did not resolve */
    HC_ECONNECT,    /* connection refused / unreachable */
    HC_ETIMEOUT,    /* a timeout expired */
    HC_ETLS,        /* TLS handshake or record failure (not certificate related) */
    HC_EVERIFY,     /* server certificate rejected */
    HC_ECAFILE,     /* CA file could not be read or has no usable certificate */
    HC_ESEND,       /* error sending */
    HC_ERECV,       /* error receiving (reset, ...) */
    HC_EEMPTY,      /* the server closed the connection without any answer */
    HC_EBADRESP,    /* the answer is not HTTP */
    HC_EPARTIAL,    /* the body ended early */
    HC_EWRITE,      /* local write error (set by the programs, not the library) */
    HC_ENOMEM,
};

extern char hc_errmsg[512];

/* ---- URLs ------------------------------------------------------------------------------ */
struct hc_url {
    int https;
    char host[256];          /* without brackets or port */
    char port[8];            /* "80" / "443" or what the URL says */
    char path[4096];         /* "/..." with the query, without the fragment */
};
int hc_parse_url(const char *s, struct hc_url *u);
/* Absolute URL of `loc` (a Location header) relative to `base`; 0 or HC_EURL. */
int hc_resolve(const struct hc_url *base, const char *loc, char *out, size_t cap);
/* "http://host[:port]/path" again (port omitted when it is the default). */
void hc_url_string(const struct hc_url *u, char *out, size_t cap);
/* The Host header value: host, plus ":port" when not the default. */
void hc_host_header(const struct hc_url *u, char *out, size_t cap);

/* ---- options ---------------------------------------------------------------------------- */
struct hc_opts {
    const char *prog;        /* "wget" / "curl", for messages */
    int idle_timeout_ms;     /* per connect / read, 0 = none */
    int64_t deadline_ms;     /* absolute CLOCK_MONOTONIC ms for the whole run, 0 = none */
    int insecure;            /* do not validate the server certificate */
    const char *cafile;      /* PEM file replacing the built-in CA set, or NULL */
    void (*info)(const char *msg);  /* progress messages ("Connecting to ..."), may be NULL */
};
extern struct hc_opts hc_opt;

int64_t hc_now_ms(void);

/* ---- connections ------------------------------------------------------------------------ */
int hc_connect(const struct hc_url *u);              /* TCP (+ TLS handshake) */
int hc_send(const void *buf, size_t n);
/* Read up to n bytes: >0 bytes, 0 at end of stream, <0 error (code in hc_errmsg, returned
 * negated). */
ssize_t hc_recv(void *buf, size_t n);
void hc_close(void);
/* After hc_connect: "TLSv1.2 / ECDHE_RSA_WITH_AES_128_GCM_SHA256" or "" for plain HTTP. */
const char *hc_tls_info(void);
/* CLOCK_MONOTONIC ms (hc_now_ms) when the last hc_connect finished TCP and TLS (0 if no TLS). */
extern int64_t hc_t_connect, hc_t_appconnect;
/* Peer address as text, after hc_connect. */
const char *hc_peer_addr(void);
/* 1 when the CPU has no RDRAND: kern36's getrandom() then is NOT cryptographically strong. */
int hc_weak_random(void);
/* What insecure mode skipped: the verification error that would have been reported, or "". */
const char *hc_insecure_note(void);

/* ---- HTTP ------------------------------------------------------------------------------- */
struct hc_resp {
    int status;
    char status_line[512];
    long long clen;          /* -1 if absent */
    int chunked;
    int no_body;             /* HEAD, 1xx, 204, 304 */
    char location[4096];
    char ctype[256];
    char content_range[128];
    /* body decoding state */
    long long left;          /* bytes left in the current chunk / Content-Length body */
    int state;               /* 0 = reading data, 1 = chunk header next, 2 = done */
};

/* Read the status line and headers. Each raw header line (without CRLF), the status line
 * first, is passed to `hdr` if not NULL. Interim 1xx responses are skipped (also given to
 * `hdr`). `head_request` = the request was HEAD (no body follows). */
int hc_read_head(struct hc_resp *r, int head_request, void (*hdr)(const char *line, void *arg), void *arg);
/* Read body bytes: >0, 0 at the end of the body, <0 negated error code. */
ssize_t hc_read_body(struct hc_resp *r, void *buf, size_t n);
int hc_is_redirect(int status);
/* Build and send a request: "METHOD path HTTP/1.1", Host, the `defaults` (NULL-terminated
 * "Name: value" lines) that the user headers do not replace, the user headers ("Name:"
 * removes a header, "Name;" sends it empty; Authorization and Cookie are left out when
 * `drop_credentials`, i.e. after a redirect to another host), Content-Length when there is
 * a body, "Connection: close", then the body. Each header line goes to `show` if not NULL
 * (and "" at the end). */
int hc_send_request(const char *method, const struct hc_url *u, const char *const *defaults,
                    const char *const *user, int nuser, int drop_credentials, const void *body,
                    long long blen, void (*show)(const char *line, void *arg), void *arg);

/* ---- trust anchors ---------------------------------------------------------------------- */
/* Parse every CERTIFICATE in a PEM buffer into trust anchors (malloc'ed). Returns the count,
 * -1 on a malformed file; *bad = certificates that could not be decoded. */
int hc_anchors_from_pem(const unsigned char *pem, size_t len, br_x509_trust_anchor **out, int *bad);
extern const br_x509_trust_anchor hc_builtin_anchors[];
extern const size_t hc_builtin_anchors_num;
extern const char hc_builtin_anchors_origin[];

#endif
