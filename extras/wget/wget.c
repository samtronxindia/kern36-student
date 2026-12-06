/* wget - kern36's own non-interactive downloader with the common options of GNU Wget.
 *
 * Not a port of GNU Wget: written for kern36 on top of httpclient/ (HTTP/1.1, shared with
 * kern36's curl) and BearSSL. See wget.1 for what is supported. Options that are not
 * supported are refused (exit 2), never ignored. Exit statuses follow GNU Wget's. */
#include <errno.h>
#include <stdarg.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "hc.h"

#define VERSION "1.0"

/* GNU Wget's exit statuses */
enum { WG_OK = 0, WG_GENERIC = 1, WG_PARSE = 2, WG_IO = 3, WG_NETWORK = 4, WG_SSL = 5, WG_PROTOCOL = 7, WG_SERVER = 8 };

static int quiet, cont;
static long max_redirect = 20;
static const char *outdoc, *agent = "Wget/kern36-" VERSION;
static const char *headers[64];
static int nheaders;
static int out_fd = -1;          /* -O FILE / -O - : opened once for all URLs */
static int warned_random;

static void usage_short(void) {
    fprintf(stderr, "Usage: wget [OPTION]... [URL]...\n\nTry 'wget --help' or 'man wget' for more options.\n");
}

static void help(void) {
    printf("Usage: wget [OPTION]... [URL]...\n"
           "kern36's own wget: a subset of GNU Wget's options (see man wget).\n\n"
           "  -h,  --help                    this help\n"
           "  -V,  --version                 show the version\n"
           "  -q,  --quiet                   no output\n"
           "  -O,  --output-document=FILE    write documents to FILE ('-' = standard output)\n"
           "  -c,  --continue                resume getting a partially-downloaded file\n"
           "  -T,  --timeout=SECONDS         connect and read timeout (0 = none; default 900)\n"
           "       --max-redirect=NUM        maximum redirections allowed (default 20)\n"
           "  -U,  --user-agent=AGENT        identify as AGENT\n"
           "       --header=STRING           insert STRING among the headers\n"
           "       --no-check-certificate    do NOT validate the server's certificate (warns)\n"
           "       --ca-certificate=FILE     trust only the CA certificates in FILE (PEM)\n");
}

__attribute__((format(printf, 1, 2))) static void say(const char *fmt, ...) {
    if (quiet) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}

/* Run-time errors: like GNU Wget, -q silences them too (usage errors are always shown). */
__attribute__((format(printf, 1, 2))) static void werr(const char *fmt, ...) {
    if (quiet) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}

static void info(const char *msg) { say("%s\n", msg); }

static int unsupported(const char *opt) {
    fprintf(stderr, "wget: option '%s': not supported in kern36's wget (see man wget)\n", opt);
    usage_short();
    return WG_PARSE;
}

static void human(long long n, char *out, size_t cap) {
    if (n < 1024) snprintf(out, cap, "%lld", n);
    else if (n < 1024 * 1024) snprintf(out, cap, "%lld.%lldK", n / 1024, n % 1024 * 10 / 1024);
    else if (n < 1024LL * 1024 * 1024) snprintf(out, cap, "%lld.%lldM", n >> 20, (n & 0xFFFFF) * 10 >> 20);
    else snprintf(out, cap, "%lld.%lldG", n >> 30, (n & 0x3FFFFFFF) * 10 >> 30);
}

static void stamp(char *out, size_t cap) {
    time_t t = time(NULL);
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(out, cap, "%Y-%m-%d %H:%M:%S", &tm);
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

/* wget's default local name: the last path segment of the ORIGINAL URL, query included;
 * "index.html" when it is empty. */
static void default_name(const struct hc_url *u, char *out, size_t cap) {
    const char *s = u->path;
    size_t pl = strcspn(u->path, "?");
    for (size_t i = 0; i < pl; i++) if (u->path[i] == '/') s = u->path + i + 1;
    if (!*s || *s == '?' || !strcmp(s, ".") || !strcmp(s, "..")) snprintf(out, cap, "index.html%s", *s == '?' ? s : "");
    else snprintf(out, cap, "%s", s);
}

/* ---- progress ---------------------------------------------------------------------------- */
static int bar_on;
static int64_t bar_t0, bar_last;
static long long bar_total, bar_start;

static void bar(const char *name, long long got, int final) {
    if (!bar_on) return;
    int64_t now = hc_now_ms();
    if (!final && now - bar_last < 250) return;
    bar_last = now;
    char g[32], sp[32];
    human(got, g, sizeof g);
    int64_t el = now - bar_t0;
    long long rate = el > 0 ? (got - bar_start) * 1000 / el : 0;
    human(rate, sp, sizeof sp);
    char barbuf[24];
    int pct = -1;
    if (bar_total > 0) {
        pct = (int)(got * 100 / bar_total);
        int fill = pct * 20 / 100;
        for (int i = 0; i < 20; i++) barbuf[i] = i < fill ? '=' : i == fill ? '>' : ' ';
        barbuf[20] = 0;
        fprintf(stderr, "\r%-20.20s %3d%%[%s] %8s  %8sB/s ", name, pct, barbuf, g, sp);
    } else {
        fprintf(stderr, "\r%-20.20s      [   <=>              ] %8s  %8sB/s ", name, g, sp);
    }
    if (final) fputc('\n', stderr);
}

/* ---- one URL ------------------------------------------------------------------------------ */

static int map_net(int e) {
    switch (e) {
    case HC_EURL: case HC_EPROTO_URL: return WG_GENERIC;
    case HC_EVERIFY: case HC_ECAFILE: return WG_SSL;
    case HC_EBADRESP: return WG_PROTOCOL;
    case HC_EWRITE: return WG_IO;
    default: return WG_NETWORK;
    }
}

static int report(int e, const struct hc_url *u) {
    if (e == HC_EVERIFY) {
        werr("ERROR: cannot verify %s's certificate: %s\n"
                        "To connect to %s insecurely, use `--no-check-certificate'.\n", u->host, hc_errmsg, u->host);
    } else if (e == HC_EDNS) {
        werr("wget: unable to resolve host address '%s'\n", u->host);
    } else {
        werr("wget: %s\n", hc_errmsg);
    }
    return map_net(e);
}

static int fetch_one(const char *url) {
    struct hc_url first, u;
    char cur[4400], ts[32];
    int r = hc_parse_url(url, &first);
    if (r) {
        werr("%s: Invalid URL: %s\n", url, hc_errmsg);
        return WG_GENERIC;
    }
    snprintf(cur, sizeof cur, "%s", url);

    /* local file: -O, or the default name (".1", ".2"... if it exists, unless -c) */
    char name[1024];
    int use_stdout = outdoc && !strcmp(outdoc, "-");
    long long restval = 0;
    if (outdoc) snprintf(name, sizeof name, "%s", use_stdout ? "-" : outdoc);
    else {
        default_name(&first, name, sizeof name);
        struct stat st;
        if (!cont && stat(name, &st) == 0) {
            char base[1024];
            snprintf(base, sizeof base, "%s", name);
            for (int i = 1; i < 10000; i++) {
                snprintf(name, sizeof name, "%.1000s.%d", base, i);
                if (stat(name, &st) != 0) break;
            }
        }
    }
    if (cont && !use_stdout) {
        struct stat st;
        if (stat(name, &st) == 0 && S_ISREG(st.st_mode)) restval = (long long)st.st_size;
    }

    for (int hop = 0;; hop++) {
        r = hc_parse_url(cur, &u);
        if (r) { werr("%s: Invalid URL: %s\n", cur, hc_errmsg); return WG_GENERIC; }
        stamp(ts, sizeof ts);
        char us[4400];
        hc_url_string(&u, us, sizeof us);
        say("--%s--  %s\n", ts, us);
        r = hc_connect(&u);
        if (r) return report(r, &u);
        if (u.https && !quiet) {
            if (hc_opt.insecure) {
                const char *n = hc_insecure_note();
                say("WARNING: --no-check-certificate: the certificate of %s is NOT verified%s%s%s\n", u.host,
                    n[0] ? " (it would have been rejected: " : "", n, n[0] ? ")" : "");
            }
            if (hc_weak_random() && !warned_random) {
                warned_random = 1;
                say("WARNING: this CPU has no RDRAND, so kern36's getrandom() is not cryptographically "
                    "strong: TLS session keys may be predictable\n");
            }
        }
        char ua[600], range[64];
        snprintf(ua, sizeof ua, "User-Agent: %s", agent);
        snprintf(range, sizeof range, "Range: bytes=%lld-", restval);
        const char *defaults[] = { ua, "Accept: */*", "Accept-Encoding: identity", restval > 0 ? range : NULL, NULL };
        r = hc_send_request("GET", &u, defaults, headers, nheaders, strcmp(u.host, first.host) != 0, NULL, 0, NULL, NULL);
        if (r) { hc_close(); return report(r, &u); }
        say("HTTP request sent, awaiting response... ");
        struct hc_resp resp;
        r = hc_read_head(&resp, 0, NULL, NULL);
        if (r) { say("\n"); hc_close(); return report(r, &u); }
        const char *reason = strchr(resp.status_line, ' ');
        say("%s\n", reason ? reason + 1 : resp.status_line);

        if (hc_is_redirect(resp.status) && resp.location[0]) {
            hc_close();
            char next[4400];
            if (hc_resolve(&u, resp.location, next, sizeof next)) { werr("wget: %s\n", hc_errmsg); return WG_PROTOCOL; }
            say("Location: %s [following]\n", next);
            if (hop >= max_redirect) {
                werr("%ld redirections exceeded.\n", max_redirect);
                return WG_SERVER;
            }
            snprintf(cur, sizeof cur, "%s", next);
            continue;
        }
        if (restval > 0 && resp.status == 416) {
            hc_close();
            say("\n    The file is already fully retrieved; nothing to do.\n\n");
            return WG_OK;
        }
        if (resp.status < 200 || resp.status >= 300) {
            hc_close();
            stamp(ts, sizeof ts);
            const char *msg = reason ? strchr(reason + 1, ' ') : NULL;
            werr("%s ERROR %d: %s.\n", ts, resp.status, msg ? msg + 1 : "");
            return WG_SERVER;
        }
        int append = 0;
        if (restval > 0) {
            long long s = -1;
            if (resp.status == 206 && sscanf(resp.content_range, "bytes %lld-", &s) == 1 && s == restval) {
                append = 1;
            } else if (resp.status == 206) {
                hc_close();
                werr("wget: the server sent a different range (%s) than asked (from %lld)\n",
                        resp.content_range, restval);
                return WG_PROTOCOL;
            } else {
                hc_close();
                werr("\n    The server does not support continued downloads, which conflicts with `-c'.\n"
                                "    Refusing to truncate existing file `%s'.\n\n", name);
                return WG_GENERIC;
            }
        }
        long long total = resp.clen >= 0 ? resp.clen + (append ? restval : 0) : -1;
        if (!quiet) {
            char h[32];
            if (total >= 0) {
                human(total, h, sizeof h);
                say("Length: %lld (%s)", total, h);
                if (append) { human(total - restval, h, sizeof h); say(", %lld (%s) remaining", total - restval, h); }
            } else {
                say("Length: unspecified");
            }
            say("%s%s%s\n", resp.ctype[0] ? " [" : "", resp.ctype, resp.ctype[0] ? "]" : "");
            say("Saving to: '%s'\n\n", use_stdout ? "STDOUT" : name);
        }
        int fd;
        if (outdoc) fd = out_fd;                       /* opened in main */
        else {
            fd = open(name, O_WRONLY | O_CREAT | O_CLOEXEC | (append ? O_APPEND : O_TRUNC), 0644);
            if (fd < 0) {
                hc_close();
                werr("%s: %s\n", name, strerror(errno));
                return WG_IO;
            }
        }
        if (outdoc && append && fd != 1) lseek(fd, 0, SEEK_END);
        bar_on = !quiet && isatty(2);
        bar_t0 = bar_last = hc_now_ms();
        bar_total = total;
        long long got = append ? restval : 0;
        bar_start = got;
        int ret = WG_OK;
        char buf[16384];
        for (;;) {
            ssize_t n = hc_read_body(&resp, buf, sizeof buf);
            if (n == 0) break;
            if (n < 0) {
                bar(name, got, 1);
                ret = report((int)-n, &u);
                break;
            }
            if (write_all(fd, buf, (size_t)n) < 0) {
                bar(name, got, 1);
                werr("wget: Cannot write to '%s' (%s).\n", name, strerror(errno));
                ret = WG_IO;
                break;
            }
            got += n;
            bar(name, got, 0);
        }
        hc_close();
        if (!outdoc && close(fd) < 0 && ret == WG_OK) {
            werr("wget: Cannot write to '%s' (%s).\n", name, strerror(errno));
            ret = WG_IO;
        }
        if (ret == WG_OK) {
            bar(name, got, 1);
            int64_t el = hc_now_ms() - bar_t0;
            char sp[32] = "--.-K";            /* too fast to measure */
            if (el > 0) human((got - bar_start) * 1000 / el, sp, sizeof sp);
            stamp(ts, sizeof ts);
            if (total >= 0) say("%s (%sB/s) - '%s' saved [%lld/%lld]\n\n", ts, sp, use_stdout ? "STDOUT" : name, got, total);
            else say("%s (%sB/s) - '%s' saved [%lld]\n\n", ts, sp, use_stdout ? "STDOUT" : name, got);
        }
        return ret;
    }
}

/* Long options: --name=VALUE or --name VALUE. */
static const struct { const char *l; char s; int arg; } longs[] = {
    { "help", 'h', 0 }, { "version", 'V', 0 }, { "quiet", 'q', 0 }, { "output-document", 'O', 1 },
    { "continue", 'c', 0 }, { "timeout", 'T', 1 }, { "max-redirect", '\001', 1 }, { "user-agent", 'U', 1 },
    { "header", '\002', 1 }, { "no-check-certificate", '\003', 0 }, { "ca-certificate", '\004', 1 },
};

int main(int argc, char **argv) {
    const char *urls[256];
    int nurls = 0, nomore = 0;
    long timeout_s = 900;
    for (int i = 1; i < argc; i++) {
        char *a = argv[i];
        if (nomore || a[0] != '-' || !a[1]) {
            if (nurls == (int)(sizeof urls / sizeof urls[0])) return unsupported("(more than 256 URLs)");
            urls[nurls++] = a;
            continue;
        }
        if (!strcmp(a, "--")) { nomore = 1; continue; }
        char one[2] = { 0, 0 };
        const char *cluster, *inline_arg = NULL;
        if (a[1] == '-') {
            size_t nl = strcspn(a + 2, "=");
            int found = -1;
            for (size_t k = 0; k < sizeof longs / sizeof longs[0]; k++)
                if (strlen(longs[k].l) == nl && !strncmp(a + 2, longs[k].l, nl)) found = (int)k;
            if (found < 0) {
                char o[128];
                snprintf(o, sizeof o, "--%.*s", (int)(nl < 100 ? nl : 100), a + 2);
                return unsupported(o);
            }
            if (a[2 + nl] == '=') {
                if (!longs[found].arg) {
                    fprintf(stderr, "wget: option '--%s' doesn't allow an argument\n", longs[found].l);
                    usage_short();
                    return WG_PARSE;
                }
                inline_arg = a + 3 + nl;
            }
            one[0] = longs[found].s;
            cluster = one;
        } else {
            cluster = a + 1;
        }
        for (const char *c = cluster; *c; c++) {
            char opt = *c;
            const char *arg = NULL;
            int takes = strchr("OTU\001\002\004", opt) != NULL;
            if (takes) {
                if (inline_arg) arg = inline_arg;
                else if (c[1] && cluster != one) arg = c + 1;
                else if (i + 1 < argc) arg = argv[++i];
                else {
                    fprintf(stderr, "wget: option requires an argument -- '%s'\n", a);
                    usage_short();
                    return WG_PARSE;
                }
            }
            switch (opt) {
            case 'h': help(); return WG_OK;
            case 'V':
                printf("kern36 wget " VERSION " (x86_64-kern36): kern36's own wget, not GNU Wget; "
                       "TLS: BearSSL 0.6 (TLS 1.2)\n");
                return WG_OK;
            case 'q': quiet = 1; break;
            case 'O': outdoc = arg; break;
            case 'c': cont = 1; break;
            case 'T': case '\001': {
                char *end;
                long v = strtol(arg, &end, 10);
                if (end == arg || *end || v < 0 || v > 1000000) {
                    fprintf(stderr, "wget: %s: Invalid %s '%s'.\n", opt == 'T' ? "--timeout" : "--max-redirect",
                            opt == 'T' ? "time period" : "number", arg);
                    return WG_PARSE;
                }
                if (opt == 'T') timeout_s = v;
                else max_redirect = v;
                break;
            }
            case 'U': agent = arg; break;
            case '\002':
                if (nheaders == (int)(sizeof headers / sizeof headers[0])) return unsupported("--header (more than 64)");
                if (!strchr(arg, ':')) {
                    fprintf(stderr, "wget: --header: Invalid header '%s'.\n", arg);
                    return WG_PARSE;
                }
                headers[nheaders++] = arg;
                break;
            case '\003': hc_opt.insecure = 1; break;
            case '\004': hc_opt.cafile = arg; break;
            default: {
                char o[3] = { '-', opt, 0 };
                return unsupported(o);
            }
            }
            if (takes) break;
        }
    }
    if (!nurls) {
        fprintf(stderr, "wget: missing URL\n");
        usage_short();
        return WG_PARSE;
    }
    if (cont && outdoc && !strcmp(outdoc, "-")) {
        fprintf(stderr, "wget: -c cannot be used with -O - (standard output)\n");
        return WG_PARSE;
    }
    if (cont && outdoc && nurls > 1) {
        fprintf(stderr, "wget: -c with -O FILE needs exactly one URL\n");
        return WG_PARSE;
    }
    hc_opt.prog = "wget";
    hc_opt.idle_timeout_ms = (int)(timeout_s * 1000);
    hc_opt.info = quiet ? NULL : info;
    if (outdoc) {
        if (!strcmp(outdoc, "-")) out_fd = 1;
        else {
            /* like wget: -O FILE is opened (and truncated, unless -c) before downloading */
            out_fd = open(outdoc, O_WRONLY | O_CREAT | O_CLOEXEC | (cont ? 0 : O_TRUNC), 0644);
            if (out_fd < 0) {
                werr("%s: %s\n", outdoc, strerror(errno));
                return WG_IO;
            }
        }
    }
    int status = WG_OK;
    for (int i = 0; i < nurls; i++) {
        int r = fetch_one(urls[i]);
        /* wget: apart from 0 and 1, lower-numbered exit codes take precedence */
        if (r == WG_OK) continue;
        if (status == WG_OK || (status == WG_GENERIC && r != WG_GENERIC) || (r != WG_GENERIC && r < status)) status = r;
    }
    if (out_fd > 1 && close(out_fd) < 0) {
        werr("wget: %s: %s\n", outdoc, strerror(errno));
        if (status == WG_OK) status = WG_IO;
    }
    return status;
}
