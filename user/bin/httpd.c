/* httpd - a small static-file web server: shows a kern36 machine serving pages.
 *
 *   httpd [-p PORT] [-r ROOT] [-c MAXCONN] [-f] [-q]
 *     -p   port (default 80, which needs root: sudo httpd; any port >= 1024 does not)
 *     -r   document root (default /var/www)
 *     -c   at most this many connections at once (default 64)
 *     -f   stay in the foreground (default: run in the background, log to /var/log/httpd.log)
 *     -q   no access log
 *
 * One process, no threads: every connection is a non-blocking socket in one poll() loop
 * (accept, read the request, then stream the file in 32 KiB pieces as the socket accepts
 * them). GET and HEAD of files (with a Content-Type from the extension) and directories
 * (index.html, else a generated listing); HTTP/1.0 and 1.1 requests, one request per
 * connection ("Connection: close"). Paths are decoded (%XX) and must stay inside the root
 * ("..": 403). Errors: 400, 403, 404, 405, 413, 500, 501. Owned by networking. */
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define REQ_MAX 8192
#define CHUNK 32768

struct conn {
    int fd, file;
    char req[REQ_MAX];
    size_t reqlen;
    char *out;                   /* headers (and generated bodies) waiting to be sent */
    size_t outlen, outpos;
    long long file_left;
    char peer[24];                 /* a.b.c.d:port */
    long long started_ms;
    int status;
    long long bytes;
    char line[256];
};

static const char *root = "/var/www";
static int maxconn = 64, quiet, logfd = 2;
static struct conn **conns;
static struct pollfd *pfds;
static int nconns;

static long long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

static void logf_(const char *fmt, ...) {
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (n > (int)sizeof b - 1) n = (int)sizeof b - 1;
    if (n > 0) { ssize_t w = write(logfd, b, (size_t)n); (void)w; }
}

static const char *mime(const char *path) {
    static const struct { const char *ext, *type; } t[] = {
        { ".html", "text/html; charset=utf-8" }, { ".htm", "text/html; charset=utf-8" },
        { ".txt", "text/plain; charset=utf-8" }, { ".c", "text/plain; charset=utf-8" },
        { ".h", "text/plain; charset=utf-8" }, { ".md", "text/plain; charset=utf-8" },
        { ".css", "text/css" }, { ".js", "application/javascript" }, { ".json", "application/json" },
        { ".png", "image/png" }, { ".jpg", "image/jpeg" }, { ".jpeg", "image/jpeg" },
        { ".gif", "image/gif" }, { ".svg", "image/svg+xml" }, { ".ico", "image/x-icon" },
        { ".pdf", "application/pdf" }, { ".tar", "application/x-tar" }, { ".gz", "application/gzip" },
    };
    const char *dot = strrchr(path, '.');
    if (dot && !strchr(dot, '/'))
        for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++) if (!strcasecmp(dot, t[i].ext)) return t[i].type;
    return "application/octet-stream";
}

static void out_append(struct conn *c, const char *s, size_t n) {
    char *nb = realloc(c->out, c->outlen + n + 1);
    if (!nb) return;
    c->out = nb;
    memcpy(c->out + c->outlen, s, n);
    c->outlen += n;
}
static void out_printf(struct conn *c, const char *fmt, ...) {
    char b[4096];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (n > 0) out_append(c, b, (size_t)n < sizeof b ? (size_t)n : sizeof b - 1);
}

static void headers(struct conn *c, int status, const char *reason, const char *type, long long len) {
    c->status = status;
    out_printf(c, "HTTP/1.1 %d %s\r\nServer: kern36-httpd/1.0\r\nContent-Type: %s\r\n"
                  "Content-Length: %lld\r\nConnection: close\r\n\r\n", status, reason, type, len);
}

static void error_page(struct conn *c, int status, const char *reason, int head) {
    char body[512];
    int n = snprintf(body, sizeof body, "<html><head><title>%d %s</title></head><body><h1>%d %s</h1>"
                                        "<hr>kern36 httpd</body></html>\n", status, reason, status, reason);
    headers(c, status, reason, "text/html; charset=utf-8", n);
    if (!head) out_append(c, body, (size_t)n);
}

static int hexval(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

/* Decode %XX, drop the query, reject anything that could leave the root. */
static int clean_path(const char *in, char *out, size_t cap) {
    size_t n = 0;
    if (in[0] != '/') return -1;
    for (const char *p = in; *p && *p != '?' && *p != '#'; p++) {
        char ch = *p;
        if (ch == '%') {
            int h = hexval(p[1]), l = h >= 0 ? hexval(p[2]) : -1;
            if (h < 0 || l < 0) return -1;
            ch = (char)(h * 16 + l);
            p += 2;
        }
        if (ch == 0) return -1;
        if (n + 1 >= cap) return -1;
        out[n++] = ch;
    }
    out[n] = 0;
    /* no ".." path component */
    for (char *s = out; (s = strstr(s, "..")); s += 2)
        if ((s == out || s[-1] == '/') && (s[2] == 0 || s[2] == '/')) return -2;
    return 0;
}

static void dir_listing(struct conn *c, const char *fs, const char *url, int head) {
    DIR *d = opendir(fs);
    if (!d) { error_page(c, 403, "Forbidden", head); return; }
    struct conn tmp;
    memset(&tmp, 0, sizeof tmp);
    out_printf(&tmp, "<html><head><title>Index of %s</title></head><body><h1>Index of %s</h1><ul>\n", url, url);
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".")) continue;
        int isdir = e->d_type == DT_DIR;
        out_printf(&tmp, "<li><a href=\"%s%s\">%s%s</a></li>\n", e->d_name, isdir ? "/" : "",
                   e->d_name, isdir ? "/" : "");
    }
    closedir(d);
    out_printf(&tmp, "</ul><hr>kern36 httpd</body></html>\n");
    /* (the links are relative: directory URLs always end in '/', see handle()) */
    headers(c, 200, "OK", "text/html; charset=utf-8", (long long)tmp.outlen);
    if (!head) out_append(c, tmp.out, tmp.outlen);
    free(tmp.out);
}

static void handle(struct conn *c) {
    char method[16], target[4096], version[16];
    char *eol = strstr(c->req, "\r\n");
    if (!eol) eol = strchr(c->req, '\n');
    if (!eol) { error_page(c, 400, "Bad Request", 0); return; }
    *eol = 0;
    snprintf(c->line, sizeof c->line, "%s", c->req);
    if (sscanf(c->req, "%15s %4095s %15s", method, target, version) != 3 || strncmp(version, "HTTP/1.", 7)) {
        error_page(c, 400, "Bad Request", 0);
        return;
    }
    int head = !strcmp(method, "HEAD");
    if (!head && strcmp(method, "GET")) {
        if (!strcmp(method, "POST") || !strcmp(method, "PUT") || !strcmp(method, "DELETE"))
            error_page(c, 405, "Method Not Allowed", 0);
        else
            error_page(c, 501, "Not Implemented", 0);
        return;
    }
    char path[4096];
    int r = clean_path(target, path, sizeof path);
    if (r == -2) { error_page(c, 403, "Forbidden", head); return; }
    if (r < 0) { error_page(c, 400, "Bad Request", head); return; }
    char fs[8192];
    snprintf(fs, sizeof fs, "%s%s", root, path);
    struct stat st;
    if (stat(fs, &st) < 0) { error_page(c, errno == EACCES ? 403 : 404, errno == EACCES ? "Forbidden" : "Not Found", head); return; }
    if (S_ISDIR(st.st_mode)) {
        if (path[strlen(path) - 1] != '/') {             /* /dir -> /dir/ */
            c->status = 301;
            out_printf(c, "HTTP/1.1 301 Moved Permanently\r\nLocation: %s/\r\nContent-Length: 0\r\n"
                          "Connection: close\r\n\r\n", path);
            return;
        }
        char idx[8300];
        snprintf(idx, sizeof idx, "%sindex.html", fs);
        if (stat(idx, &st) == 0 && S_ISREG(st.st_mode)) {
            strcpy(fs, idx);
        } else {
            dir_listing(c, fs, path, head);
            return;
        }
    }
    if (!S_ISREG(st.st_mode)) { error_page(c, 403, "Forbidden", head); return; }
    int fd = open(fs, O_RDONLY | O_CLOEXEC);
    if (fd < 0) { error_page(c, errno == EACCES ? 403 : 500, errno == EACCES ? "Forbidden" : "Internal Server Error", head); return; }
    headers(c, 200, "OK", mime(fs), (long long)st.st_size);
    if (head) { close(fd); return; }
    c->file = fd;
    c->file_left = (long long)st.st_size;
}

static void conn_close(int i) {
    struct conn *c = conns[i];
    if (!quiet && c->status) {
        logf_("%s \"%s\" %d %lld %lldms\n", c->peer, c->line, c->status, c->bytes, now_ms() - c->started_ms);
    }
    close(c->fd);
    if (c->file >= 0) close(c->file);
    free(c->out);
    free(c);
    conns[i] = conns[nconns - 1];
    pfds[i + 1] = pfds[nconns];
    nconns--;
}

/* Send what we can; returns 1 when the response is complete. */
static int conn_send(struct conn *c) {
    for (;;) {
        if (c->outpos < c->outlen) {
            ssize_t w = send(c->fd, c->out + c->outpos, c->outlen - c->outpos, MSG_NOSIGNAL);
            if (w < 0) return errno == EAGAIN ? 0 : -1;
            c->outpos += (size_t)w;
            c->bytes += w;
            continue;
        }
        if (c->file < 0 || c->file_left <= 0) return 1;
        char buf[CHUNK];
        ssize_t n = read(c->file, buf, sizeof buf);
        if (n <= 0) return -1;
        c->file_left -= n;
        free(c->out);
        c->out = malloc((size_t)n);
        if (!c->out) return -1;
        memcpy(c->out, buf, (size_t)n);
        c->outlen = (size_t)n;
        c->outpos = 0;
    }
}

int main(int argc, char **argv) {
    int port = 80, foreground = 0, ch;
    while ((ch = getopt(argc, argv, "p:r:c:fq")) != -1) {
        switch (ch) {
        case 'p': port = atoi(optarg); break;
        case 'r': root = optarg; break;
        case 'c': maxconn = atoi(optarg); break;
        case 'f': foreground = 1; break;
        case 'q': quiet = 1; break;
        default:
            fprintf(stderr, "usage: httpd [-p port] [-r root] [-c maxconn] [-f] [-q]\n");
            return 2;
        }
    }
    if (maxconn < 1) maxconn = 1;
    signal(SIGPIPE, SIG_IGN);
    struct stat st;
    if (stat(root, &st) < 0 || !S_ISDIR(st.st_mode)) { fprintf(stderr, "httpd: %s: not a directory\n", root); return 1; }
    int ls = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (ls < 0) { perror("httpd: socket"); return 1; }
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in me;
    memset(&me, 0, sizeof me);
    me.sin_family = AF_INET;
    me.sin_port = htons((uint16_t)port);
    if (bind(ls, (struct sockaddr *)&me, sizeof me) < 0) {
        fprintf(stderr, "httpd: bind port %d: %s%s\n", port, strerror(errno), errno == EACCES ? " (ports below 1024 need root)" : "");
        return 1;
    }
    if (listen(ls, 128) < 0) { perror("httpd: listen"); return 1; }
    if (!foreground) {
        pid_t pid = fork();
        if (pid < 0) { perror("httpd: fork"); return 1; }
        if (pid > 0) { printf("httpd: serving %s on port %d (pid %d)\n", root, port, pid); return 0; }
        setsid();
        mkdir("/var/log", 0755);
        int lf = open("/var/log/httpd.log", O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        logfd = lf >= 0 ? lf : open("/dev/null", O_WRONLY);
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) { dup2(dn, 0); dup2(dn, 1); dup2(dn, 2); if (dn > 2) close(dn); }
    } else {
        printf("httpd: serving %s on port %d\n", root, port);
        fflush(stdout);
    }
    conns = calloc((size_t)maxconn, sizeof *conns);
    pfds = calloc((size_t)maxconn + 1, sizeof *pfds);
    if (!conns || !pfds) return 1;
    pfds[0].fd = ls;
    for (;;) {
        pfds[0].events = nconns < maxconn ? POLLIN : 0;
        for (int i = 0; i < nconns; i++) {
            struct conn *c = conns[i];
            int sending = c->outlen > 0 || c->file >= 0;
            pfds[i + 1].fd = c->fd;
            pfds[i + 1].events = sending ? POLLOUT : POLLIN;
        }
        int r = poll(pfds, (nfds_t)nconns + 1, 30000);
        if (r < 0) { if (errno == EINTR) continue; perror("httpd: poll"); return 1; }
        long long now = now_ms();
        for (int i = nconns - 1; i >= 0; i--) {
            struct conn *c = conns[i];
            short re = pfds[i + 1].revents;
            if (!re) {
                if (now - c->started_ms > 60000) conn_close(i);    /* idle client */
                continue;
            }
            int sending = c->outlen > 0 || c->file >= 0;
            if (!sending) {
                ssize_t n = recv(c->fd, c->req + c->reqlen, REQ_MAX - 1 - c->reqlen, 0);
                if (n <= 0) { if (n < 0 && errno == EAGAIN) continue; conn_close(i); continue; }
                c->reqlen += (size_t)n;
                c->req[c->reqlen] = 0;
                if (strstr(c->req, "\r\n\r\n") || strstr(c->req, "\n\n")) handle(c);
                else if (c->reqlen >= REQ_MAX - 1) error_page(c, 413, "Request Entity Too Large", 0);
                else continue;
            }
            int done = conn_send(c);
            if (done != 0) {
                if (done > 0) shutdown(c->fd, SHUT_WR);
                conn_close(i);
            }
        }
        if (pfds[0].revents & POLLIN) {
            while (nconns < maxconn) {
                struct sockaddr_in peer;
                socklen_t pl = sizeof peer;
                int fd = accept4(ls, (struct sockaddr *)&peer, &pl, SOCK_NONBLOCK | SOCK_CLOEXEC);
                if (fd < 0) break;
                struct conn *c = calloc(1, sizeof *c);
                if (!c) { close(fd); break; }
                c->fd = fd;
                c->file = -1;
                c->started_ms = now;
                char ip[16];
                inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof ip);
                snprintf(c->peer, sizeof c->peer, "%s:%u", ip, ntohs(peer.sin_port));
                setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
                conns[nconns++] = c;
            }
        }
    }
}
