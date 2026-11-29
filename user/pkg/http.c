/* http.c - a small HTTP/1.1 client for pkg: GET only, Content-Length and chunked bodies,
 * up to 5 redirects (http: only), timeouts on connect and on every read, no TLS, no
 * keep-alive (one connection per request, "Connection: close"), no resume.
 *
 * HTTP Basic authentication (RFC 7617) for sources with [auth=NAME]: the credentials are
 * sent as "Authorization: Basic base64(user:password)" to the host and port of the source
 * URL only. A redirect to another host or port is followed WITHOUT them, so a server (or
 * anyone who can forge a redirect) cannot make pkg hand the password to a third party.
 * Over plain HTTP the header is readable by anyone who can watch the network: it keeps
 * casual visitors out, it does not protect against an eavesdropper. User names and
 * passwords in URLs (http://user:pass@host/) are refused: they would end up in logs and
 * in the output of `pkg sources`.
 *
 * It uses only the BSD socket API (<sys/socket.h>, <netdb.h>), so the same code runs on
 * kern36 and on the Linux build host. When the C library has no socket API this file
 * compiles to stubs (PKG_NO_HTTP) and pkg reports that http: sources are unsupported. */
#include "pkgcore.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#if !defined(PKG_NO_HTTP) && !__has_include(<sys/socket.h>)
#define PKG_NO_HTTP 1
#endif

/* Overwrite a secret before freeing it (volatile: the stores cannot be optimised away). */
__attribute__((unused)) static void wipe(char *p) {
    if (!p) return;
    volatile char *v = p;
    while (*v) *v++ = 0;
}

char *base64_encode(const void *data, size_t n) {
    static const char tab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const unsigned char *d = data;
    char *out = xmalloc((n + 2) / 3 * 4 + 1), *o = out;
    for (size_t i = 0; i < n; i += 3) {
        unsigned v = (unsigned)d[i] << 16 | (i + 1 < n ? (unsigned)d[i + 1] << 8 : 0) | (i + 2 < n ? d[i + 2] : 0);
        *o++ = tab[v >> 18 & 63];
        *o++ = tab[v >> 12 & 63];
        *o++ = i + 1 < n ? tab[v >> 6 & 63] : '=';
        *o++ = i + 2 < n ? tab[v & 63] : '=';
    }
    *o = 0;
    return out;
}

#ifdef PKG_NO_HTTP
int http_supported(void) { return 0; }
int http_get(const char *url, int fd, uint64_t maxsize, const char *cred, char *err, size_t errlen) {
    (void)url; (void)fd; (void)maxsize; (void)cred;
    snprintf(err, errlen, "http: support is not compiled into this pkg (no socket API in the C library)");
    return -1;
}
#else
#include <fcntl.h>
#include <poll.h>
#include <netdb.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/socket.h>

int http_supported(void) { return 1; }

static int timeout_ms(void) {
    const char *t = getenv("PKG_HTTP_TIMEOUT");     /* seconds */
    long v = t ? strtol(t, 0, 10) : 0;
    return (v > 0 && v < 3600 ? (int)v : 30) * 1000;
}

struct url { char host[256]; char port[8]; char *path; };

static int parse_url(const char *u, struct url *out, char *err, size_t errlen) {
    if (strncasecmp(u, "http://", 7)) { snprintf(err, errlen, "%s: only http:// URLs are supported", u); return -1; }
    const char *h = u + 7, *slash = strchr(h, '/');
    size_t hl = slash ? (size_t)(slash - h) : strlen(h);
    if (memchr(h, '@', hl)) { snprintf(err, errlen, "%s: user names in URLs are not supported", u); return -1; }
    const char *colon = memchr(h, ':', hl);
    size_t namelen = colon ? (size_t)(colon - h) : hl;
    if (namelen == 0 || namelen >= sizeof out->host) { snprintf(err, errlen, "%s: bad host", u); return -1; }
    memcpy(out->host, h, namelen);
    out->host[namelen] = 0;
    strcpy(out->port, "80");
    if (colon) {
        size_t pl = hl - namelen - 1;
        if (pl == 0 || pl >= sizeof out->port) { snprintf(err, errlen, "%s: bad port", u); return -1; }
        memcpy(out->port, colon + 1, pl);
        out->port[pl] = 0;
        for (char *c = out->port; *c; c++) if (*c < '0' || *c > '9') { snprintf(err, errlen, "%s: bad port", u); return -1; }
    }
    out->path = xstrdup(slash ? slash : "/");
    for (char *c = out->path; *c; c++)
        if ((unsigned char)*c <= ' ' || *c == 0x7f) { snprintf(err, errlen, "%s: spaces or control characters in URL", u); free(out->path); return -1; }
    return 0;
}

/* Connect with a timeout: non-blocking connect, poll for writability, SO_ERROR. */
static int dial(const struct url *u, char *err, size_t errlen) {
    struct addrinfo hints, *res = 0;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    int g = getaddrinfo(u->host, u->port, &hints, &res);
    if (g != 0 || !res) { snprintf(err, errlen, "%s: cannot resolve host: %s", u->host, gai_strerror(g)); return -1; }
    int fd = -1, last = 0;
    for (struct addrinfo *a = res; a; a = a->ai_next) {
        fd = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (fd < 0) { last = errno; continue; }
        int fl = fcntl(fd, F_GETFL);
        int nb = fl >= 0 && fcntl(fd, F_SETFL, fl | O_NONBLOCK) == 0;
        int r = connect(fd, a->ai_addr, a->ai_addrlen);
        if (r < 0 && nb && (errno == EINPROGRESS || errno == EAGAIN)) {
            struct pollfd p = { fd, POLLOUT, 0 };
            int pr;
            do pr = poll(&p, 1, timeout_ms()); while (pr < 0 && errno == EINTR);
            if (pr == 0) { r = -1; errno = ETIMEDOUT; }
            else if (pr < 0) r = -1;
            else {
                int soerr = 0;
                socklen_t sl = sizeof soerr;
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) < 0) r = -1;
                else if (soerr) { errno = soerr; r = -1; }
                else r = 0;
            }
        }
        if (r == 0) {
            if (nb) fcntl(fd, F_SETFL, fl);
            break;
        }
        last = errno;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) snprintf(err, errlen, "connect to %s:%s: %s", u->host, u->port, strerror(last));
    return fd;
}

/* Buffered reading from the socket with a timeout per read. */
struct conn { int fd; char buf[16384]; size_t pos, len; int eof; char *err; size_t errlen; };

static int fill(struct conn *c) {
    if (c->eof) return 0;
    struct pollfd p = { c->fd, POLLIN, 0 };
    int pr;
    do pr = poll(&p, 1, timeout_ms()); while (pr < 0 && errno == EINTR);
    if (pr == 0) { snprintf(c->err, c->errlen, "timed out waiting for the server"); return -1; }
    if (pr < 0) { snprintf(c->err, c->errlen, "poll: %s", strerror(errno)); return -1; }
    ssize_t n;
    do n = recv(c->fd, c->buf, sizeof c->buf, 0); while (n < 0 && errno == EINTR);
    if (n < 0) { snprintf(c->err, c->errlen, "recv: %s", strerror(errno)); return -1; }
    if (n == 0) { c->eof = 1; return 0; }
    c->pos = 0;
    c->len = (size_t)n;
    return 1;
}

/* One header line without CRLF; -1 error, 0 EOF before any byte. */
static int get_line(struct conn *c, char *out, size_t cap) {
    size_t n = 0;
    for (;;) {
        if (c->pos == c->len) {
            int f = fill(c);
            if (f < 0) return -1;
            if (f == 0) { if (n == 0) return 0; break; }
        }
        char ch = c->buf[c->pos++];
        if (ch == '\n') break;
        if (n + 1 >= cap) { snprintf(c->err, c->errlen, "header line too long"); return -1; }
        out[n++] = ch;
    }
    if (n && out[n - 1] == '\r') n--;
    out[n] = 0;
    return 1;
}

/* Copy exactly `len` body bytes to fd (or until EOF if len is (uint64_t)-1). */
static int body_copy(struct conn *c, int fd, uint64_t len, uint64_t *total, uint64_t maxsize) {
    while (len) {
        if (c->pos == c->len) {
            int f = fill(c);
            if (f < 0) return -1;
            if (f == 0) {
                if (len == (uint64_t)-1) return 0;
                snprintf(c->err, c->errlen, "connection closed before the end of the body");
                return -1;
            }
        }
        size_t n = c->len - c->pos;
        if (len != (uint64_t)-1 && n > len) n = (size_t)len;
        if (maxsize && *total + n > maxsize) {
            snprintf(c->err, c->errlen, "the server sent more than the expected %lu bytes", (unsigned long)maxsize);
            return -1;
        }
        if (write_all(fd, c->buf + c->pos, n) < 0) { snprintf(c->err, c->errlen, "write: %s", strerror(errno)); return -1; }
        c->pos += n;
        *total += n;
        if (len != (uint64_t)-1) len -= n;
    }
    return 0;
}

/* authz: the value of an Authorization header to send, or NULL. withheld: credentials exist
 * but were not sent (another host), for the message on a 401. */
static int one_request(const char *url, int fd, uint64_t maxsize, const char *authz, int withheld,
                       char **redirect, char *err, size_t errlen) {
    struct url u;
    *redirect = 0;
    if (parse_url(url, &u, err, errlen) < 0) return -1;
    int s = dial(&u, err, errlen);
    if (s < 0) { free(u.path); return -1; }
    char *req = xasprintf("GET %s HTTP/1.1\r\nHost: %s%s%s\r\nUser-Agent: k36pkg/%s\r\n%s%s%s"
                          "Accept: */*\r\nAccept-Encoding: identity\r\nConnection: close\r\n\r\n",
                          u.path, u.host, strcmp(u.port, "80") ? ":" : "", strcmp(u.port, "80") ? u.port : "",
                          PKG_TOOL_VERSION, authz ? "Authorization: " : "", authz ? authz : "", authz ? "\r\n" : "");
    free(u.path);
    int r = write_all(s, req, strlen(req));
    wipe(req);                              /* the credentials: do not leave them in the heap */
    free(req);
    if (r < 0) { snprintf(err, errlen, "send: %s", strerror(errno)); close(s); return -1; }
    struct conn *c = xcalloc(1, sizeof *c);
    c->fd = s; c->err = err; c->errlen = errlen;
    char line[4096];
    int status = 0, chunked = 0, have_len = 0;
    uint64_t clen = 0, total = 0;
    int k = get_line(c, line, sizeof line);
    if (k <= 0) { if (k == 0) snprintf(err, errlen, "empty reply from server"); goto fail; }
    if (strncmp(line, "HTTP/1.", 7) || strlen(line) < 12) { snprintf(err, errlen, "not an HTTP reply: '%.60s'", line); goto fail; }
    status = atoi(line + 9);
    for (;;) {
        k = get_line(c, line, sizeof line);
        if (k < 0) goto fail;
        if (k == 0) { snprintf(err, errlen, "connection closed in the headers"); goto fail; }
        if (!line[0]) break;
        char *colon = strchr(line, ':');
        if (!colon) continue;
        *colon = 0;
        char *v = str_trim(colon + 1);
        if (!strcasecmp(line, "Content-Length")) {
            if (parse_u64(v, &clen) < 0) { snprintf(err, errlen, "bad Content-Length"); goto fail; }
            have_len = 1;
        } else if (!strcasecmp(line, "Transfer-Encoding")) {
            if (strcasecmp(v, "chunked") && strcasecmp(v, "identity")) { snprintf(err, errlen, "unsupported Transfer-Encoding '%s'", v); goto fail; }
            chunked = !strcasecmp(v, "chunked");
        } else if (!strcasecmp(line, "Location")) {
            free(*redirect);
            *redirect = xstrdup(v);
        }
    }
    if (status >= 300 && status < 400 && status != 304 && status != 305 && *redirect) {
        close(s);
        free(c);
        return 1;
    }
    free(*redirect);
    *redirect = 0;
    if (status == 401) {
        snprintf(err, errlen, "server answered 401 (Unauthorized) for %s: %s", url,
                 authz ? "the user name or password in the source's auth file was not accepted"
                 : withheld ? "the credentials are not sent to a host other than the source's (redirect)"
                 : "the server wants a password: add [auth=NAME] to the source (see sources.list(5))");
        goto fail;
    }
    if (status != 200) { snprintf(err, errlen, "server answered %d for %s", status, url); goto fail; }
    if (chunked) {
        for (;;) {
            k = get_line(c, line, sizeof line);
            if (k <= 0) { if (k == 0) snprintf(err, errlen, "connection closed inside a chunked body"); goto fail; }
            char *end;
            unsigned long long n = strtoull(line, &end, 16);
            if (end == line || (*end && *end != ';' && *end != ' ')) { snprintf(err, errlen, "bad chunk size line"); goto fail; }
            if (n == 0) {
                /* trailers until an empty line */
                do { k = get_line(c, line, sizeof line); } while (k > 0 && line[0]);
                break;
            }
            if (body_copy(c, fd, n, &total, maxsize) < 0) goto fail;
            k = get_line(c, line, sizeof line);           /* CRLF after the chunk */
            if (k <= 0 || line[0]) { snprintf(err, errlen, "bad chunk terminator"); goto fail; }
        }
    } else if (have_len) {
        if (maxsize && clen > maxsize) { snprintf(err, errlen, "Content-Length %lu is larger than the expected %lu bytes", (unsigned long)clen, (unsigned long)maxsize); goto fail; }
        if (body_copy(c, fd, clen, &total, maxsize) < 0) goto fail;
    } else {
        if (body_copy(c, fd, (uint64_t)-1, &total, maxsize) < 0) goto fail;
    }
    close(s);
    free(c);
    return 0;
fail:
    close(s);
    free(c);
    free(*redirect);
    *redirect = 0;
    return -1;
}

/* Same host (case-insensitive) and port as the source URL? Only then are credentials sent. */
static int same_origin(const struct url *a, const char *url) {
    struct url b;
    char e[200];
    if (parse_url(url, &b, e, sizeof e) < 0) return 0;
    free(b.path);
    return !strcasecmp(a->host, b.host) && !strcmp(a->port, b.port);
}

int http_get(const char *url, int fd, uint64_t maxsize, const char *cred, char *err, size_t errlen) {
    struct url origin;
    if (parse_url(url, &origin, err, errlen) < 0) return -1;
    free(origin.path);
    char *authz = 0;
    if (cred) {
        char *b = base64_encode(cred, strlen(cred));
        authz = xasprintf("Basic %s", b);
        wipe(b);
        free(b);
    }
    char *cur = xstrdup(url);
    int rc = -1;
    for (int hops = 0; hops <= 5; hops++) {
        if (ftruncate(fd, 0) < 0 || lseek(fd, 0, SEEK_SET) < 0) {
            /* fd may be a pipe in tests: ignore */
        }
        char *redirect = 0;
        int same = same_origin(&origin, cur);
        if (authz && !same) pkg_note("not sending the credentials to %s (not the source's host)", cur);
        int r = one_request(cur, fd, maxsize, same ? authz : 0, authz && !same, &redirect, err, errlen);
        if (r <= 0) { rc = r; goto out; }
        /* relative redirects: "/path" on the same host */
        char *next;
        if (redirect[0] == '/') {
            const char *h = cur + 7, *slash = strchr(h, '/');
            size_t hl = slash ? (size_t)(slash - cur) : strlen(cur);
            next = xasprintf("%.*s%s", (int)hl, cur, redirect);
        } else if (!strncasecmp(redirect, "http://", 7)) next = xstrdup(redirect);
        else {
            snprintf(err, errlen, "refusing redirect to '%s' (only http:// is supported)", redirect);
            free(redirect);
            goto out;
        }
        free(redirect);
        pkg_note("redirected to %s", next);
        free(cur);
        cur = next;
    }
    snprintf(err, errlen, "too many redirects");
out:
    free(cur);
    wipe(authz);
    free(authz);
    return rc;
}
#endif
