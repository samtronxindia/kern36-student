/* hc_url.c - URL parsing and redirect resolution for kern36's wget and curl. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "hc.h"

char hc_errmsg[512];

/* scheme://[user@]host[:port][/path][?query][#fragment]; no scheme means http. */
int hc_parse_url(const char *s, struct hc_url *u) {
    memset(u, 0, sizeof *u);
    for (const char *p = s; *p; p++)
        if ((unsigned char)*p <= ' ' || *p == 0x7f) {
            snprintf(hc_errmsg, sizeof hc_errmsg, "URL contains a space or control character: %s", s);
            return HC_EURL;
        }
    const char *sep = strstr(s, "://");
    if (sep) {
        size_t sl = (size_t)(sep - s);
        if (sl == 4 && !strncasecmp(s, "http", 4)) u->https = 0;
        else if (sl == 5 && !strncasecmp(s, "https", 5)) u->https = 1;
        else {
            snprintf(hc_errmsg, sizeof hc_errmsg, "Protocol \"%.*s\" not supported (only http:// and https://)",
                     (int)(sl < 32 ? sl : 32), s);
            return HC_EPROTO_URL;
        }
        s = sep + 3;
    }
    size_t al = strcspn(s, "/?#");
    const char *auth = s, *rest = s + al;
    if (memchr(auth, '@', al)) {
        snprintf(hc_errmsg, sizeof hc_errmsg, "user names and passwords in URLs are not supported");
        return HC_EURL;
    }
    if (al && auth[0] == '[') {
        snprintf(hc_errmsg, sizeof hc_errmsg, "IPv6 addresses are not supported (kern36 is IPv4 only)");
        return HC_EURL;
    }
    const char *colon = memchr(auth, ':', al);
    size_t hl = colon ? (size_t)(colon - auth) : al;
    if (hl == 0 || hl >= sizeof u->host) {
        snprintf(hc_errmsg, sizeof hc_errmsg, "no host name in URL, or host name too long");
        return HC_EURL;
    }
    memcpy(u->host, auth, hl);
    for (char *h = u->host; *h; h++)                      /* host names are case-insensitive */
        if (*h >= 'A' && *h <= 'Z') *h = (char)(*h + 32);
    strcpy(u->port, u->https ? "443" : "80");
    if (colon) {
        size_t pl = al - hl - 1;
        unsigned long v = 0;
        int ok = pl > 0 && pl <= 5;
        for (size_t i = 0; ok && i < pl; i++) {
            if (colon[1 + i] < '0' || colon[1 + i] > '9') ok = 0;
            else v = v * 10 + (unsigned long)(colon[1 + i] - '0');
        }
        if (!ok || v == 0 || v > 65535) {
            snprintf(hc_errmsg, sizeof hc_errmsg, "bad port number in URL");
            return HC_EURL;
        }
        snprintf(u->port, sizeof u->port, "%lu", v);
    }
    size_t rl = strcspn(rest, "#");
    if (rl + 2 > sizeof u->path) {
        snprintf(hc_errmsg, sizeof hc_errmsg, "URL too long");
        return HC_EURL;
    }
    if (rl == 0 || rest[0] != '/') u->path[0] = '/';        /* "host?q" -> "/?q" */
    strncat(u->path, rest, rl);
    return HC_OK;
}

static int default_port(const struct hc_url *u) {
    return !strcmp(u->port, u->https ? "443" : "80");
}

void hc_host_header(const struct hc_url *u, char *out, size_t cap) {
    snprintf(out, cap, "%s%s%s", u->host, default_port(u) ? "" : ":", default_port(u) ? "" : u->port);
}

void hc_url_string(const struct hc_url *u, char *out, size_t cap) {
    char hh[300];
    hc_host_header(u, hh, sizeof hh);
    snprintf(out, cap, "%s://%s%s", u->https ? "https" : "http", hh, u->path);
}

/* RFC 3986 section 5.2 for the cases servers use: absolute URL, "//host/...", "/path",
 * "?query" and a relative path (with "." and ".." segments removed). */
int hc_resolve(const struct hc_url *b, const char *loc, char *out, size_t cap) {
    char origin[400], path[8192];
    char hh[300];
    hc_host_header(b, hh, sizeof hh);
    snprintf(origin, sizeof origin, "%s://%s", b->https ? "https" : "http", hh);
    const char *colon = strchr(loc, ':'), *slash = strchr(loc, '/');
    if (colon && (!slash || colon < slash) && colon > loc) {      /* has a scheme */
        if ((size_t)snprintf(out, cap, "%s", loc) >= cap) goto toolong;
        return HC_OK;
    }
    if (loc[0] == '/' && loc[1] == '/') {
        if ((size_t)snprintf(out, cap, "%s:%s", b->https ? "https" : "http", loc) >= cap) goto toolong;
        return HC_OK;
    }
    if (loc[0] == '/') snprintf(path, sizeof path, "%s", loc);
    else if (loc[0] == '?') {
        size_t pl = strcspn(b->path, "?");
        snprintf(path, sizeof path, "%.*s%s", (int)pl, b->path, loc);
    } else {
        size_t pl = strcspn(b->path, "?");
        const char *ls = b->path;
        for (size_t i = 0; i < pl; i++) if (b->path[i] == '/') ls = b->path + i;
        snprintf(path, sizeof path, "%.*s%s", (int)(ls - b->path + 1), b->path, loc);
    }
    /* remove dot segments in the path part (before '?') */
    char outp[8192];
    size_t o = 0, qpos = strcspn(path, "?");
    size_t i = 0;
    while (i < qpos) {
        size_t seg = i + 1, e = seg;                       /* path[i] == '/' */
        while (e < qpos && path[e] != '/') e++;
        size_t sl = e - seg;
        if (sl == 1 && path[seg] == '.') {
            if (e == qpos) outp[o++] = '/';
        } else if (sl == 2 && path[seg] == '.' && path[seg + 1] == '.') {
            while (o > 0 && outp[o - 1] != '/') o--;      /* drop the last segment */
            if (o > 0) o--;
            if (e == qpos) outp[o++] = '/';
        } else {
            if (o + sl + 2 >= sizeof outp) goto toolong;
            outp[o++] = '/';
            memcpy(outp + o, path + seg, sl);
            o += sl;
        }
        i = e;
    }
    if (o == 0) outp[o++] = '/';
    outp[o] = 0;
    if ((size_t)snprintf(out, cap, "%s%s%s", origin, outp, path + qpos) >= cap) goto toolong;
    return HC_OK;
toolong:
    snprintf(hc_errmsg, sizeof hc_errmsg, "redirect URL too long");
    return HC_EURL;
}
