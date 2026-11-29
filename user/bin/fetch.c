/* fetch - download a URL with HTTP/1.1 GET (plain HTTP only: there is NO HTTPS, kern36 has
 * no TLS library; an https:// URL is refused with a clear message).
 *
 *   fetch [-q] [-v] [-o FILE] [-m MAXREDIRS] [-T SECONDS] URL
 *
 * Writes the body to standard output, or to FILE (-o; "-o -" is stdout). Follows redirects
 * (301, 302, 303, 307, 308; at most 5 unless -m), understands Content-Length and chunked
 * transfer coding, sends "Connection: close". -v prints the request and response headers on
 * standard error; without -q a summary line goes there too. Exit status 0 for a 2xx response,
 * 1 for HTTP errors (the body of the error page is still written), 2 for network errors.
 * Owned by networking; the package manager uses the same socket calls through the C library. */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static int verbose, quiet, timeout_s = 30;

struct url { char host[256]; char port[8]; char path[2048]; };

static int parse_url(const char *u, struct url *out) {
    if (!strncasecmp(u, "https://", 8)) {
        fprintf(stderr, "fetch: %s: HTTPS is not supported (kern36 has no TLS); use http://\n", u);
        return -1;
    }
    if (!strncasecmp(u, "http://", 7)) u += 7;
    else if (strstr(u, "://")) { fprintf(stderr, "fetch: %s: only http:// URLs are supported\n", u); return -1; }
    const char *slash = strchr(u, '/');
    size_t hl = slash ? (size_t)(slash - u) : strlen(u);
    if (hl == 0 || hl >= sizeof out->host) { fprintf(stderr, "fetch: bad URL\n"); return -1; }
    memcpy(out->host, u, hl);
    out->host[hl] = 0;
    char *at = strrchr(out->host, '@');                 /* user:pass@ is ignored */
    if (at) memmove(out->host, at + 1, strlen(at + 1) + 1);
    strcpy(out->port, "80");
    char *colon = strchr(out->host, ':');
    if (colon) {
        *colon = 0;
        if (!colon[1] || strlen(colon + 1) >= sizeof out->port) { fprintf(stderr, "fetch: bad port\n"); return -1; }
        strcpy(out->port, colon + 1);
    }
    snprintf(out->path, sizeof out->path, "%s", slash ? slash : "/");
    char *hash = strchr(out->path, '#');
    if (hash) *hash = 0;
    return 0;
}

/* ---- buffered reading from the socket with a timeout ------------------------------------ */
static int sock_fd;
static char rbuf[65536];
static size_t rpos, rlen;

static ssize_t fill(void) {
    if (rpos < rlen) return (ssize_t)(rlen - rpos);
    for (;;) {
        struct pollfd p = { sock_fd, POLLIN, 0 };
        int r = poll(&p, 1, timeout_s * 1000);
        if (r < 0 && errno == EINTR) continue;
        if (r == 0) { errno = ETIMEDOUT; return -1; }
        ssize_t n = read(sock_fd, rbuf, sizeof rbuf);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return n;
        rpos = 0;
        rlen = (size_t)n;
        return n;
    }
}

static int getline_crlf(char *out, size_t cap) {
    size_t n = 0;
    for (;;) {
        ssize_t f = fill();
        if (f <= 0) return n ? (int)n : -1;
        char c = rbuf[rpos++];
        if (c == '\n') break;
        if (n + 1 < cap) out[n++] = c;
    }
    if (n && out[n - 1] == '\r') n--;
    out[n] = 0;
    return (int)n;
}

static unsigned long long total;
static int out_fd = 1;

static int emit(const char *b, size_t n) {
    total += n;
    while (n) {
        ssize_t w = write(out_fd, b, n);
        if (w < 0) { if (errno == EINTR) continue; perror("fetch: write"); return -1; }
        b += w;
        n -= (size_t)w;
    }
    return 0;
}

/* Copy `len` bytes (or everything to EOF if len < 0). */
static int copy_body(long long len) {
    while (len != 0) {
        ssize_t f = fill();
        if (f < 0) { fprintf(stderr, "fetch: read: %s\n", strerror(errno)); return -1; }
        if (f == 0) {
            if (len > 0) { fprintf(stderr, "fetch: connection closed %lld bytes early\n", len); return -1; }
            return 0;
        }
        size_t n = (size_t)f;
        if (len > 0 && (long long)n > len) n = (size_t)len;
        if (emit(rbuf + rpos, n) < 0) return -1;
        rpos += n;
        if (len > 0) len -= (long long)n;
    }
    return 0;
}

static int copy_chunked(void) {
    char line[256];
    for (;;) {
        if (getline_crlf(line, sizeof line) < 0) { fprintf(stderr, "fetch: truncated chunked body\n"); return -1; }
        char *end;
        unsigned long long sz = strtoull(line, &end, 16);
        if (end == line) { fprintf(stderr, "fetch: bad chunk header '%s'\n", line); return -1; }
        if (sz == 0) {
            while (getline_crlf(line, sizeof line) > 0) {}   /* trailers */
            return 0;
        }
        if (copy_body((long long)sz) < 0) return -1;
        if (getline_crlf(line, sizeof line) < 0) return -1;  /* CRLF after the data */
    }
}

static int dial(const struct url *u) {
    struct addrinfo hints = { 0 }, *ai, *a;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    int g = getaddrinfo(u->host, u->port, &hints, &ai);
    if (g) { fprintf(stderr, "fetch: %s: %s\n", u->host, gai_strerror(g)); return -1; }
    int s = -1, err = 0;
    for (a = ai; a; a = a->ai_next) {
        s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (s < 0) { err = errno; continue; }
        struct timeval tv = { timeout_s, 0 };
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        if (connect(s, a->ai_addr, a->ai_addrlen) == 0) break;
        err = errno == EINPROGRESS ? ETIMEDOUT : errno;
        close(s);
        s = -1;
    }
    freeaddrinfo(ai);
    if (s < 0) fprintf(stderr, "fetch: connect to %s:%s: %s\n", u->host, u->port, strerror(err));
    return s;
}

int main(int argc, char **argv) {
    const char *outfile = NULL;
    int maxredir = 5, c;
    while ((c = getopt(argc, argv, "qvo:m:T:")) != -1) {
        switch (c) {
        case 'q': quiet = 1; break;
        case 'v': verbose = 1; break;
        case 'o': outfile = optarg; break;
        case 'm': maxredir = atoi(optarg); break;
        case 'T': timeout_s = atoi(optarg); break;
        default:
        usage:
            fprintf(stderr, "usage: fetch [-q] [-v] [-o file] [-m maxredirs] [-T secs] http://host[:port]/path\n");
            return 2;
        }
    }
    if (optind != argc - 1) goto usage;
    char cur[4096];
    snprintf(cur, sizeof cur, "%s", argv[optind]);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int hop = 0;; hop++) {
        struct url u;
        if (parse_url(cur, &u) < 0) return 2;
        sock_fd = dial(&u);
        if (sock_fd < 0) return 2;
        rpos = rlen = 0;
        char req[4096];
        int hostport = strcmp(u.port, "80");
        int n = snprintf(req, sizeof req,
                         "GET %s HTTP/1.1\r\nHost: %s%s%s\r\nUser-Agent: kern36-fetch/1.0\r\n"
                         "Accept: */*\r\nConnection: close\r\n\r\n",
                         u.path, u.host, hostport ? ":" : "", hostport ? u.port : "");
        if (verbose) fprintf(stderr, "> %.*s", n, req);
        if (send(sock_fd, req, (size_t)n, MSG_NOSIGNAL) != n) { perror("fetch: send"); return 2; }
        char line[4096];
        if (getline_crlf(line, sizeof line) < 0) { fprintf(stderr, "fetch: no response from %s\n", u.host); return 2; }
        if (verbose) fprintf(stderr, "< %s\n", line);
        int status = 0;
        if (sscanf(line, "HTTP/%*d.%*d %d", &status) != 1) { fprintf(stderr, "fetch: bad status line '%s'\n", line); return 2; }
        long long clen = -1;
        int chunked = 0;
        char location[4096] = "";
        while (getline_crlf(line, sizeof line) > 0) {
            if (verbose) fprintf(stderr, "< %s\n", line);
            char *v = strchr(line, ':');
            if (!v) continue;
            *v++ = 0;
            while (*v == ' ' || *v == '\t') v++;
            if (!strcasecmp(line, "Content-Length")) clen = strtoll(v, NULL, 10);
            else if (!strcasecmp(line, "Transfer-Encoding") && strstr(v, "chunked")) chunked = 1;
            else if (!strcasecmp(line, "Location")) snprintf(location, sizeof location, "%s", v);
        }
        if ((status == 301 || status == 302 || status == 303 || status == 307 || status == 308) && location[0]) {
            close(sock_fd);
            if (hop >= maxredir) { fprintf(stderr, "fetch: too many redirects\n"); return 1; }
            if (!quiet) fprintf(stderr, "fetch: %d redirect to %s\n", status, location);
            if (location[0] == '/') {
                char tmp[4096];
                snprintf(tmp, sizeof tmp, "http://%s:%s%s", u.host, u.port, location);
                strcpy(cur, tmp);
            } else if (strstr(location, "://")) {
                strcpy(cur, location);
            } else {                                     /* relative to the current path */
                char base[2048];
                snprintf(base, sizeof base, "%s", u.path);
                char *ls = strrchr(base, '/');
                if (ls) ls[1] = 0;
                char tmp[4096];
                snprintf(tmp, sizeof tmp, "http://%s:%s%s%s", u.host, u.port, base, location);
                strcpy(cur, tmp);
            }
            continue;
        }
        if (outfile && strcmp(outfile, "-")) {
            out_fd = open(outfile, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (out_fd < 0) { fprintf(stderr, "fetch: %s: %s\n", outfile, strerror(errno)); return 2; }
        }
        int r = chunked ? copy_chunked() : copy_body(clen);
        close(sock_fd);
        if (out_fd != 1 && close(out_fd) < 0) { perror("fetch: close"); return 2; }
        clock_gettime(CLOCK_MONOTONIC, &t1);
        long ms = (t1.tv_sec - t0.tv_sec) * 1000L + (t1.tv_nsec - t0.tv_nsec) / 1000000;
        if (!quiet)
            fprintf(stderr, "fetch: %s: HTTP %d, %llu bytes in %ld.%03ld s (%llu KiB/s)\n", cur, status, total,
                    ms / 1000, ms % 1000, ms ? total * 1000 / 1024 / (unsigned long long)ms : 0);
        if (r < 0) return 2;
        if (status >= 400 || status < 200) { if (!quiet) fprintf(stderr, "fetch: server returned %d\n", status); return 1; }
        return 0;
    }
}
