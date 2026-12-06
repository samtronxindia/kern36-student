/* curl - kern36's own small HTTP/HTTPS client with the common options of curl(1).
 *
 * Not a port of curl/libcurl: written for kern36 on top of httpclient/ (HTTP/1.1, shared
 * with kern36's wget) and BearSSL. See curl.1 for what is supported. Options that are not
 * supported are refused (exit 2), never ignored. Exit statuses follow curl's. */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "hc.h"

#define VERSION "1.0"

/* curl's exit codes (the ones this curl can produce) */
enum {
    C_OK = 0, C_UNSUPPORTED_PROTOCOL = 1, C_USAGE = 2, C_URL_MALFORMAT = 3, C_RESOLVE = 6,
    C_CONNECT = 7, C_WEIRD_REPLY = 8, C_PARTIAL = 18, C_HTTP_ERROR = 22, C_WRITE = 23,
    C_READ_FILE = 26, C_TIMEOUT = 28, C_SSL_CONNECT = 35, C_TOO_MANY_REDIRECTS = 47,
    C_EMPTY_REPLY = 52, C_SEND = 55, C_RECV = 56, C_PEER_VERIFY = 60, C_CACERT = 77,
};

static int silent, show_error, fail_http, head_only, include_hdrs, verbose, follow;
static long max_redirs = 50;
static const char *outfile, *method, *agent = "curl/kern36-" VERSION, *writeout;
static int remote_name;
static const char *headers[64];
static int nheaders;
static char *data;
static size_t data_len;
static int have_data;

static int out_fd = -1;
static long long downloaded;
static int num_redirects;
static char effective_url[4400];
static int warned_insecure, warned_random;
static int64_t t_start, t_connect, t_appconnect, t_end;

static void usage_short(void) {
    fprintf(stderr, "curl: try 'curl --help' or 'man curl' for more information\n");
}

static void help(void) {
    printf("Usage: curl [options...] <url>\n"
           "kern36's own curl: a subset of curl's options (see man curl).\n"
           " -A, --user-agent NAME    send User-Agent NAME\n"
           "     --cacert FILE        trust only the CA certificates in FILE (PEM)\n"
           " -d, --data DATA          HTTP POST DATA (@FILE: read it from FILE, @- stdin)\n"
           "     --data-raw DATA      HTTP POST DATA, no @ processing\n"
           " -f, --fail               fail (exit 22) on HTTP errors, no output\n"
           " -H, --header LINE        add a request header (\"Name:\" removes one)\n"
           " -h, --help               this help\n"
           " -I, --head               show the response headers only (HEAD request)\n"
           " -i, --include            include the response headers in the output\n"
           " -k, --insecure           do NOT verify the server certificate (warns)\n"
           " -L, --location           follow redirects\n"
           " -m, --max-time SECONDS   maximum time for the whole transfer\n"
           "     --max-redirs NUM     maximum number of redirects with -L (default 50)\n"
           " -o, --output FILE        write to FILE instead of standard output\n"
           " -O, --remote-name        write to a file named like the remote file\n"
           " -S, --show-error         show errors even with -s\n"
           " -s, --silent             silent mode: no error messages or warnings\n"
           " -v, --verbose            show the connection, request and response headers\n"
           " -V, --version            show the version\n"
           " -w, --write-out FORMAT   %%{http_code} %%{response_code} %%{size_download}\n"
           "                          %%{url_effective} %%{num_redirects} %%{time_total}\n"
           "                          %%{time_connect} %%{time_appconnect} after the transfer\n"
           " -X, --request METHOD     use METHOD instead of GET\n");
}

static void err(int code, const char *fmt, const char *arg) {
    if (silent && !show_error) return;
    fprintf(stderr, "curl: (%d) ", code);
    fprintf(stderr, fmt, arg);
    fputc('\n', stderr);
}

static int map_hc(int e) {
    switch (e) {
    case HC_EURL: return C_URL_MALFORMAT;
    case HC_EPROTO_URL: return C_UNSUPPORTED_PROTOCOL;
    case HC_EDNS: return C_RESOLVE;
    case HC_ECONNECT: return C_CONNECT;
    case HC_ETIMEOUT: return C_TIMEOUT;
    case HC_EVERIFY: return C_PEER_VERIFY;
    case HC_ECAFILE: return C_CACERT;
    case HC_ESEND: return C_SEND;
    case HC_EEMPTY: return C_EMPTY_REPLY;
    case HC_EBADRESP: return C_WEIRD_REPLY;
    case HC_EPARTIAL: return C_PARTIAL;
    case HC_EWRITE: return C_WRITE;
    case HC_ETLS: return C_SSL_CONNECT;
    default: return C_RECV;
    }
}

static int fail_hc(int e) {
    int c = map_hc(e);
    err(c, "%s", hc_errmsg);
    return c;
}

static void vinfo(const char *msg) {
    fprintf(stderr, "* %s\n", msg);
}

static void show_req(const char *line, void *arg) {
    (void)arg;
    fprintf(stderr, "> %s\n", line);
}

static int write_all(int fd, const void *buf, size_t n) {
    const char *p = buf;
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

static int hdr_write_failed;

static void on_header(const char *line, void *arg) {
    int to_output = *(int *)arg;
    if (verbose) fprintf(stderr, "< %s\n", line);
    if (to_output && out_fd >= 0) {
        char b[8300];
        int k = snprintf(b, sizeof b, "%s\r\n", line);
        if (k > (int)sizeof b - 1) k = (int)sizeof b - 1;
        if (write_all(out_fd, b, (size_t)k) < 0) hdr_write_failed = 1;
    }
}

/* -O: the last path segment of the URL, without the query. */
static int remote_file_name(const struct hc_url *u, char *out, size_t cap) {
    size_t pl = strcspn(u->path, "?");
    const char *s = u->path;
    for (size_t i = 0; i < pl; i++) if (u->path[i] == '/') s = u->path + i + 1;
    size_t n = (size_t)(u->path + pl - s);
    if (n == 0 || n >= cap) return -1;
    memcpy(out, s, n);
    out[n] = 0;
    return 0;
}

static int open_output(const struct hc_url *first) {
    if (out_fd >= 0) return C_OK;
    const char *name = outfile;
    char rn[256];
    if (remote_name) {
        if (remote_file_name(first, rn, sizeof rn) < 0) {
            err(C_WRITE, "%s", "Remote file name has no length");
            return C_WRITE;
        }
        name = rn;
    }
    if (!name || !strcmp(name, "-")) { out_fd = 1; return C_OK; }
    out_fd = open(name, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (out_fd < 0) {
        char m[600];
        snprintf(m, sizeof m, "Failed to open the file %s: %s", name, strerror(errno));
        err(C_WRITE, "%s", m);
        return C_WRITE;
    }
    return C_OK;
}

static void tls_warnings(const struct hc_url *u) {
    if (!u->https || (silent && !show_error)) return;
    if (hc_opt.insecure && !warned_insecure) {
        warned_insecure = 1;
        const char *n = hc_insecure_note();
        fprintf(stderr, "curl: warning: --insecure: the certificate of %s is NOT verified%s%s%s\n", u->host,
                n[0] ? " (it would have been rejected: " : "", n, n[0] ? ")" : "");
    }
    if (hc_weak_random() && !warned_random) {
        warned_random = 1;
        fprintf(stderr, "curl: warning: this CPU has no RDRAND, so kern36's getrandom() is not "
                        "cryptographically strong: TLS session keys may be predictable\n");
    }
}

static int do_writeout(int status) {
    char out[8192];
    size_t o = 0;
    for (const char *p = writeout; *p && o < sizeof out - 512; p++) {
        if (*p == '\\' && p[1]) {
            p++;
            out[o++] = *p == 'n' ? '\n' : *p == 't' ? '\t' : *p == 'r' ? '\r' : *p;
        } else if (*p == '%' && p[1] == '%') {
            out[o++] = '%';
            p++;
        } else if (*p == '%' && p[1] == '{') {
            const char *e = strchr(p, '}');
            size_t n = (size_t)(e - p - 2);
            const char *v = p + 2;
            if (!strncmp(v, "http_code", n) && n == 9) o += (size_t)snprintf(out + o, 8, "%03d", status);
            else if (!strncmp(v, "response_code", n) && n == 13) o += (size_t)snprintf(out + o, 8, "%03d", status);
            else if (!strncmp(v, "size_download", n) && n == 13) o += (size_t)snprintf(out + o, 32, "%lld", downloaded);
            else if (!strncmp(v, "num_redirects", n) && n == 13) o += (size_t)snprintf(out + o, 32, "%d", num_redirects);
            else if (!strncmp(v, "time_", 5)) {
                int64_t t = v[5] == 't' ? t_end : v[5] == 'c' ? t_connect : t_appconnect;
                int64_t d = t ? t - t_start : 0;
                o += (size_t)snprintf(out + o, 32, "%lld.%03lld000", (long long)(d / 1000), (long long)(d % 1000));
            } else o += (size_t)snprintf(out + o, 500, "%.480s", effective_url);   /* url_effective */
            p = e;
        } else {
            out[o++] = *p;
        }
    }
    return write_all(1, out, o);
}

static int check_writeout(const char *w) {
    for (const char *p = w; *p; p++) {
        if (*p == '%' && p[1] == '%') { p++; continue; }
        if (*p != '%') continue;
        if (p[1] != '{') return -1;
        const char *e = strchr(p, '}');
        if (!e) return -1;
        size_t n = (size_t)(e - p - 2);
        static const char *ok[] = { "http_code", "response_code", "size_download", "url_effective", "num_redirects",
                                   "time_total", "time_connect", "time_appconnect" };
        int found = 0;
        for (size_t i = 0; i < sizeof ok / sizeof ok[0]; i++)
            if (strlen(ok[i]) == n && !strncmp(p + 2, ok[i], n)) found = 1;
        if (!found) return -1;
        p = e;
    }
    return 0;
}

/* -d: "@file" reads the file (or stdin for "@-") and drops CR and LF like curl; several -d
 * are joined with '&'. */
static int add_data(const char *arg, int raw) {
    char *add = NULL;
    size_t alen = 0;
    if (!raw && arg[0] == '@') {
        int fd = strcmp(arg + 1, "-") ? open(arg + 1, O_RDONLY | O_CLOEXEC) : 0;
        if (fd < 0) {
            fprintf(stderr, "curl: Failed to open %s: %s\n", arg + 1, strerror(errno));
            return C_READ_FILE;
        }
        size_t cap = 4096;
        add = malloc(cap);
        for (;;) {
            if (!add) { fprintf(stderr, "curl: out of memory\n"); return C_READ_FILE; }
            if (alen == cap) { char *n = realloc(add, cap *= 2); if (!n) { free(add); add = NULL; continue; } add = n; }
            ssize_t r = read(fd, add + alen, cap - alen);
            if (r < 0 && errno == EINTR) continue;
            if (r < 0) { fprintf(stderr, "curl: read %s: %s\n", arg + 1, strerror(errno)); return C_READ_FILE; }
            if (r == 0) break;
            alen += (size_t)r;
        }
        if (fd) close(fd);
        size_t k = 0;
        for (size_t i = 0; i < alen; i++) if (add[i] != '\r' && add[i] != '\n') add[k++] = add[i];
        alen = k;
    } else {
        add = strdup(arg);
        if (!add) return C_READ_FILE;
        alen = strlen(add);
    }
    char *nd = realloc(data, data_len + alen + 2);
    if (!nd) return C_READ_FILE;
    data = nd;
    if (have_data) data[data_len++] = '&';
    memcpy(data + data_len, add, alen);
    data_len += alen;
    data[data_len] = 0;
    free(add);
    have_data = 1;
    return C_OK;
}

static int parse_seconds(const char *s, int64_t *ms) {
    char *end;
    double v = strtod(s, &end);
    if (end == s || *end || v < 0 || v > 1e9) return -1;
    *ms = (int64_t)(v * 1000 + 0.5);
    return 0;
}

static int unsupported(const char *opt) {
    fprintf(stderr, "curl: option %s: not supported in kern36's curl (see man curl)\n", opt);
    usage_short();
    return C_USAGE;
}

int main(int argc, char **argv) {
    const char *url = NULL, *cafile = NULL;
    int64_t max_time_ms = 0;
    int nomore = 0;
    static const struct { const char *l; char s; int arg; } longs[] = {
        { "output", 'o', 1 }, { "remote-name", 'O', 0 }, { "location", 'L', 0 }, { "silent", 's', 0 },
        { "show-error", 'S', 0 }, { "fail", 'f', 0 }, { "head", 'I', 0 }, { "include", 'i', 0 },
        { "verbose", 'v', 0 }, { "header", 'H', 1 }, { "user-agent", 'A', 1 }, { "request", 'X', 1 },
        { "data", 'd', 1 }, { "data-raw", '\001', 1 }, { "insecure", 'k', 0 }, { "cacert", '\002', 1 },
        { "max-time", 'm', 1 }, { "write-out", 'w', 1 }, { "max-redirs", '\003', 1 }, { "help", 'h', 0 },
        { "version", 'V', 0 },
    };
    for (int i = 1; i < argc; i++) {
        char *a = argv[i];
        if (nomore || a[0] != '-' || !a[1]) {
            if (url) return unsupported("(more than one URL)");
            url = a;
            continue;
        }
        if (!strcmp(a, "--")) { nomore = 1; continue; }
        char shorts[2] = { 0, 0 };
        const char *cluster;
        if (a[1] == '-') {                                 /* --long [ARG] */
            int found = -1;
            for (size_t k = 0; k < sizeof longs / sizeof longs[0]; k++)
                if (!strcmp(a + 2, longs[k].l)) found = (int)k;
            if (found < 0) return unsupported(a);
            shorts[0] = longs[found].s;
            cluster = shorts;
        } else {
            cluster = a + 1;
        }
        for (const char *c = cluster; *c; c++) {
            char opt = *c;
            const char *optarg = NULL;
            int takes = strchr("oHAXdmw\001\002\003", opt) != NULL;
            if (takes) {
                if (c[1] && cluster != shorts) optarg = c + 1;
                else if (i + 1 < argc) optarg = argv[++i];
                else {
                    fprintf(stderr, "curl: option %s: requires parameter\n", a);
                    usage_short();
                    return C_USAGE;
                }
            }
            switch (opt) {
            case 'o': outfile = optarg; remote_name = 0; break;
            case 'O': remote_name = 1; outfile = NULL; break;
            case 'L': follow = 1; break;
            case 's': silent = 1; break;
            case 'S': show_error = 1; break;
            case 'f': fail_http = 1; break;
            case 'I': head_only = 1; break;
            case 'i': include_hdrs = 1; break;
            case 'v': verbose = 1; break;
            case 'k': hc_opt.insecure = 1; break;
            case 'H':
                if (nheaders == (int)(sizeof headers / sizeof headers[0])) return unsupported("-H (more than 64)");
                headers[nheaders++] = optarg;
                break;
            case 'A': agent = optarg; break;
            case 'X': method = optarg; break;
            case 'd': case '\001': {
                int r = add_data(optarg, opt == '\001');
                if (r) return r;
                break;
            }
            case '\002': cafile = optarg; break;
            case 'm':
                if (parse_seconds(optarg, &max_time_ms) < 0) {
                    fprintf(stderr, "curl: option -m: expected a number of seconds\n");
                    return C_USAGE;
                }
                break;
            case 'w':
                if (optarg[0] == '@' || check_writeout(optarg) < 0)
                    return unsupported("-w with this format (only %{http_code}, %{response_code}, "
                                       "%{size_download}, %{url_effective}, %{num_redirects}, %{time_total}, "
                                       "%{time_connect}, %{time_appconnect})");
                writeout = optarg;
                break;
            case '\003': {
                char *end;
                max_redirs = strtol(optarg, &end, 10);
                if (end == optarg || *end || max_redirs < -1) {
                    fprintf(stderr, "curl: option --max-redirs: expected a number\n");
                    return C_USAGE;
                }
                break;
            }
            case 'h': help(); return C_OK;
            case 'V':
                printf("curl " VERSION " (x86_64-kern36) kern36's own curl, not curl/libcurl; TLS: BearSSL 0.6 (TLS 1.2)\n"
                       "Protocols: http https\nFeatures: SSL\n");
                return C_OK;
            default: {
                char o[3] = { '-', opt, 0 };
                return unsupported(o);
            }
            }
            if (takes) break;                          /* the rest of the cluster was the argument */
        }
    }
    if (!url) {
        fprintf(stderr, "curl: no URL specified\n");
        usage_short();
        return C_USAGE;
    }
    if (head_only && have_data) {
        fprintf(stderr, "curl: You can only select one HTTP request method! You asked for both POST (-d) and HEAD (-I).\n");
        return C_USAGE;
    }

    signal(SIGPIPE, SIG_IGN);       /* like curl: a closed pipe is a write error (exit 23) */
    hc_opt.prog = "curl";
    hc_opt.cafile = cafile;
    hc_opt.info = verbose ? vinfo : NULL;
    t_start = hc_now_ms();
    if (max_time_ms > 0) hc_opt.deadline_ms = t_start + max_time_ms;

    const char *m = method ? method : head_only ? "HEAD" : have_data ? "POST" : "GET";
    char cur[4400];
    snprintf(cur, sizeof cur, "%s", url);
    struct hc_url first, u;
    int r = hc_parse_url(cur, &first);
    if (r) return fail_hc(r);
    int status = 0, ret = C_OK;
    int with_body = have_data;
    for (int hop = 0;; hop++) {
        r = hc_parse_url(cur, &u);
        if (r) { ret = fail_hc(r); break; }
        hc_url_string(&u, effective_url, sizeof effective_url);
        r = hc_connect(&u);
        if (r) { ret = fail_hc(r); break; }
        t_connect = hc_t_connect;
        t_appconnect = hc_t_appconnect;
        if (verbose && u.https) fprintf(stderr, "* SSL connection using %s\n", hc_tls_info());
        tls_warnings(&u);
        char ua[600];
        snprintf(ua, sizeof ua, "User-Agent: %s", agent);
        const char *defaults[] = { ua, "Accept: */*",
                                   with_body ? "Content-Type: application/x-www-form-urlencoded" : NULL, NULL };
        int other_host = strcmp(u.host, first.host) != 0;
        r = hc_send_request(m, &u, defaults, headers, nheaders, other_host, with_body ? data : NULL,
                            with_body ? (long long)data_len : 0, verbose ? show_req : NULL, NULL);
        if (r) { ret = fail_hc(r); hc_close(); break; }
        struct hc_resp resp;
        int hdr_to_out = (include_hdrs || head_only) && !fail_http;
        /* headers go to the output, which must be open first (not for -f: decided below) */
        if (hdr_to_out && (r = open_output(&first)) != C_OK) { hc_close(); return r; }
        r = hc_read_head(&resp, !strcasecmp(m, "HEAD"), on_header, &hdr_to_out);
        if (r) { ret = fail_hc(r); hc_close(); break; }
        status = resp.status;
        if (verbose) fprintf(stderr, "<\n");
        if (hdr_to_out && write_all(out_fd, "\r\n", 2) < 0) hdr_write_failed = 1;
        if (hdr_write_failed) { err(C_WRITE, "%s", "Failure writing output"); hc_close(); return C_WRITE; }
        if (follow && hc_is_redirect(status) && resp.location[0]) {
            hc_close();
            if (max_redirs >= 0 && num_redirects >= max_redirs) {
                char mm[64];
                snprintf(mm, sizeof mm, "%ld", max_redirs);
                err(C_TOO_MANY_REDIRECTS, "Maximum (%s) redirects followed", mm);
                ret = C_TOO_MANY_REDIRECTS;
                break;
            }
            char next[4400];
            if ((r = hc_resolve(&u, resp.location, next, sizeof next)) != HC_OK) { ret = fail_hc(r); break; }
            if (verbose) fprintf(stderr, "* Issue another request to this URL: '%s'\n", next);
            num_redirects++;
            /* like curl: 303 turns anything but HEAD into GET; 301/302 turn POST into GET */
            if (!method && ((status == 303 && strcasecmp(m, "HEAD")) ||
                            ((status == 301 || status == 302) && !strcasecmp(m, "POST")))) {
                m = "GET";
                with_body = 0;
            }
            snprintf(cur, sizeof cur, "%s", next);
            continue;
        }
        if (fail_http && status >= 400) {
            char mm[32];
            snprintf(mm, sizeof mm, "%d", status);
            err(C_HTTP_ERROR, "The requested URL returned error: %s", mm);
            hc_close();
            ret = C_HTTP_ERROR;
            break;
        }
        if ((r = open_output(&first)) != C_OK) { hc_close(); return r; }
        char buf[16384];
        for (;;) {
            ssize_t n = hc_read_body(&resp, buf, sizeof buf);
            if (n == 0) break;
            if (n < 0) { ret = fail_hc((int)-n); break; }
            if (write_all(out_fd, buf, (size_t)n) < 0) {
                char mm[200];
                snprintf(mm, sizeof mm, "Failure writing output to destination: %s", strerror(errno));
                err(C_WRITE, "%s", mm);
                ret = C_WRITE;
                break;
            }
            downloaded += n;
        }
        hc_close();
        if (verbose && !ret) fprintf(stderr, "* Closing connection\n");
        break;
    }
    if (out_fd > 1 && close(out_fd) < 0 && !ret) {
        err(C_WRITE, "%s", "Failure writing output");
        ret = C_WRITE;
    }
    t_end = hc_now_ms();
    if (writeout) do_writeout(status);
    return ret;
}
