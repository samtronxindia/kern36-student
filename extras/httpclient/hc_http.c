/* hc_http.c - HTTP/1.1 response parsing for kern36's wget and curl: status line, headers,
 * and bodies delimited by Content-Length, chunked transfer coding or the end of the
 * connection. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "hc.h"

static unsigned char rbuf[16384];
static size_t rpos, rlen;
static int rerr;                 /* sticky error from the connection (negated code) */

static int fill(void) {
    if (rpos < rlen) return 1;
    if (rerr) return rerr;
    ssize_t n = hc_recv(rbuf, sizeof rbuf);
    if (n < 0) return rerr = (int)n;
    rpos = 0;
    rlen = (size_t)n;
    return n > 0;
}

/* One line without CR/LF. >=0 length, -1 at EOF before any byte, <-1 negated error. Over-long
 * lines are an error. */
static int get_line(char *out, size_t cap) {
    size_t n = 0;
    for (;;) {
        int f = fill();
        if (f < 0) return f;       /* hc_recv never fails with HC_EURL (1), so -1 = EOF only */
        if (f == 0) {
            if (n == 0) return -1;
            break;
        }
        char c = (char)rbuf[rpos++];
        if (c == '\n') break;
        if (n + 1 >= cap) return -HC_EBADRESP;
        out[n++] = c;
    }
    if (n && out[n - 1] == '\r') n--;
    out[n] = 0;
    return (int)n;
}

int hc_is_redirect(int s) { return s == 301 || s == 302 || s == 303 || s == 307 || s == 308; }

int hc_read_head(struct hc_resp *r, int head_request, void (*hdr)(const char *, void *), void *arg) {
    char line[8192];
    rpos = rlen = 0;
    rerr = 0;
again:
    memset(r, 0, sizeof *r);
    r->clen = -1;
    int n = get_line(line, sizeof line);
    if (n == -1) {
        snprintf(hc_errmsg, sizeof hc_errmsg, "Empty reply from server");
        return HC_EEMPTY;
    }
    if (n < -1) {
        if (-n != HC_EBADRESP) return -n;
        snprintf(hc_errmsg, sizeof hc_errmsg, "status line too long");
        return HC_EBADRESP;
    }
    int major = 0, minor = 0, status = 0, consumed = 0;
    if (sscanf(line, "HTTP/%d.%d %3d%n", &major, &minor, &status, &consumed) != 3 || major != 1 ||
        status < 100 || status > 999 || (line[consumed] && line[consumed] != ' ')) {
        snprintf(hc_errmsg, sizeof hc_errmsg, "the server did not answer with HTTP/1.x (got \"%.60s\")", line);
        return HC_EBADRESP;
    }
    r->status = status;
    snprintf(r->status_line, sizeof r->status_line, "%s", line);
    if (hdr) hdr(line, arg);
    for (;;) {
        n = get_line(line, sizeof line);
        if (n < -1) {
            if (-n == HC_EBADRESP) snprintf(hc_errmsg, sizeof hc_errmsg, "header line too long");
            return -n;
        }
        if (n == -1) {
            snprintf(hc_errmsg, sizeof hc_errmsg, "connection closed in the middle of the headers");
            return HC_EPARTIAL;
        }
        if (n == 0) break;
        if (hdr) hdr(line, arg);
        char *v = strchr(line, ':');
        if (!v) continue;
        *v++ = 0;
        while (*v == ' ' || *v == '\t') v++;
        size_t vl = strlen(v);
        while (vl && (v[vl - 1] == ' ' || v[vl - 1] == '\t')) v[--vl] = 0;
        if (!strcasecmp(line, "Content-Length")) {
            char *end;
            long long cl = strtoll(v, &end, 10);
            if (end == v || *end || cl < 0 || (r->clen >= 0 && r->clen != cl)) {
                snprintf(hc_errmsg, sizeof hc_errmsg, "bad Content-Length \"%.40s\"", v);
                return HC_EBADRESP;
            }
            r->clen = cl;
        } else if (!strcasecmp(line, "Transfer-Encoding")) {
            if (strcasestr(v, "chunked")) r->chunked = 1;
        } else if (!strcasecmp(line, "Location")) {
            snprintf(r->location, sizeof r->location, "%s", v);
        } else if (!strcasecmp(line, "Content-Type")) {
            snprintf(r->ctype, sizeof r->ctype, "%s", v);
        } else if (!strcasecmp(line, "Content-Range")) {
            snprintf(r->content_range, sizeof r->content_range, "%s", v);
        }
    }
    if (status >= 100 && status < 200) {            /* 100 Continue and friends: skip */
        if (hdr) hdr("", arg);
        goto again;
    }
    r->no_body = head_request || status == 204 || status == 304;
    if (r->no_body) r->state = 2;
    else if (r->chunked) { r->state = 1; r->clen = -1; }   /* chunked wins (RFC 9112 6.3) */
    else r->left = r->clen;                                 /* -1: until the connection closes */
    return HC_OK;
}

ssize_t hc_read_body(struct hc_resp *r, void *buf, size_t n) {
    char line[256];
    for (;;) {
        if (r->state == 2) return 0;
        if (r->state == 1) {                        /* chunk-size [; ext] CRLF */
            int k = get_line(line, sizeof line);
            if (k < -1) return k;
            if (k == -1) {
                snprintf(hc_errmsg, sizeof hc_errmsg, "transfer closed with outstanding read data remaining (chunked)");
                return -HC_EPARTIAL;
            }
            char *end;
            unsigned long long sz = strtoull(line, &end, 16);
            if (end == line || (*end && *end != ';' && *end != ' ' && *end != '\t') || sz > (1ULL << 50)) {
                snprintf(hc_errmsg, sizeof hc_errmsg, "bad chunk header \"%.40s\"", line);
                return -HC_EBADRESP;
            }
            if (sz == 0) {                          /* trailers up to the empty line */
                while ((k = get_line(line, sizeof line)) > 0) {}
                r->state = 2;
                return 0;
            }
            r->left = (long long)sz;
            r->state = 0;
            continue;
        }
        if (r->left == 0) {
            if (!r->chunked) { r->state = 2; return 0; }
            int k = get_line(line, sizeof line);    /* the CRLF after the chunk data */
            if (k < -1) return k;
            if (k == -1) {
                snprintf(hc_errmsg, sizeof hc_errmsg, "transfer closed in a chunk");
                return -HC_EPARTIAL;
            }
            if (k > 0) {
                snprintf(hc_errmsg, sizeof hc_errmsg, "missing CRLF after chunk data");
                return -HC_EBADRESP;
            }
            r->state = 1;
            continue;
        }
        int f = fill();
        if (f < 0) return f;
        if (f == 0) {
            if (r->left < 0) { r->state = 2; return 0; }   /* close-delimited body: done */
            snprintf(hc_errmsg, sizeof hc_errmsg, "transfer closed with %lld bytes remaining to read", r->left);
            return -HC_EPARTIAL;
        }
        size_t m = rlen - rpos;
        if (m > n) m = n;
        if (r->left >= 0 && (long long)m > r->left) m = (size_t)r->left;
        memcpy(buf, rbuf + rpos, m);
        rpos += m;
        if (r->left > 0) r->left -= (long long)m;
        return (ssize_t)m;
    }
}

/* Does `line` ("Name: value", "Name:" or "Name;") have header name `name`? */
static int is_header(const char *line, const char *name) {
    size_t n = strlen(name);
    return !strncasecmp(line, name, n) && (line[n] == ':' || line[n] == ';');
}

int hc_send_request(const char *method, const struct hc_url *u, const char *const *defaults,
                    const char *const *user, int nuser, int drop_credentials, const void *body,
                    long long blen, void (*show)(const char *line, void *arg), void *arg) {
    static char req[32768];
    size_t len = 0;
    char line[8300];
#define ADD(...) do {                                                                       \
        int k_ = snprintf(line, sizeof line, __VA_ARGS__);                                  \
        if (k_ < 0 || (size_t)k_ >= sizeof line || len + (size_t)k_ + 2 >= sizeof req) {     \
            snprintf(hc_errmsg, sizeof hc_errmsg, "request headers too long");              \
            return HC_EURL;                                                                 \
        }                                                                                   \
        if (show) show(line, arg);                                                          \
        memcpy(req + len, line, (size_t)k_);                                                \
        len += (size_t)k_;                                                                  \
        req[len++] = '\r';                                                                  \
        req[len++] = '\n';                                                                  \
    } while (0)
    for (int i = 0; i < nuser; i++)
        if (strpbrk(user[i], "\r\n")) {
            snprintf(hc_errmsg, sizeof hc_errmsg, "header contains a line break");
            return HC_EURL;
        }
    ADD("%s %s HTTP/1.1", method, u->path);
    static const char *const fixed[] = { "Host", "Content-Length", "Connection", NULL };
    int user_has[3] = { 0, 0, 0 };
    for (int i = 0; i < nuser; i++)
        for (int f = 0; fixed[f]; f++)
            if (is_header(user[i], fixed[f])) user_has[f] = 1;
    if (!user_has[0]) {
        char hh[300];
        hc_host_header(u, hh, sizeof hh);
        ADD("Host: %s", hh);
    }
    for (int d = 0; defaults && defaults[d]; d++) {
        size_t nl = strcspn(defaults[d], ":");
        char name[64];
        snprintf(name, sizeof name, "%.*s", (int)(nl < 63 ? nl : 63), defaults[d]);
        int overridden = 0;
        for (int i = 0; i < nuser; i++)
            if (is_header(user[i], name)) overridden = 1;
        if (!overridden) ADD("%s", defaults[d]);
    }
    for (int i = 0; i < nuser; i++) {
        const char *h = user[i];
        size_t nl = strcspn(h, ":;");
        if (nl == 0 || !h[nl]) continue;                     /* no name or no ':' */
        if (drop_credentials && (is_header(h, "Authorization") || is_header(h, "Cookie"))) continue;
        const char *v = h + nl + 1;
        while (*v == ' ' || *v == '\t') v++;
        if (h[nl] == ':' && !*v) continue;                   /* "Name:" removes a header */
        if (h[nl] == ';') ADD("%.*s:", (int)nl, h);           /* "Name;" sends it empty */
        else ADD("%s", h);
    }
    if (body && !user_has[1]) ADD("Content-Length: %lld", blen);
    if (!user_has[2]) ADD("Connection: close");
    if (show) show("", arg);
    req[len++] = '\r';
    req[len++] = '\n';
#undef ADD
    int r = hc_send(req, len);
    if (!r && body && blen > 0) r = hc_send(body, (size_t)blen);
    return r;
}
