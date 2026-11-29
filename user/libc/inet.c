/* inet.c - IPv4 address conversion: inet_pton/ntop/aton/ntoa/addr. Owned by networking.
 * inet_pton accepts only the strict dotted quad (four decimal parts 0-255, no leading
 * zeros: "010.1.1.1" is rejected, as by glibc); inet_aton/inet_addr accept the historic
 * forms too (a, a.b, a.b.c, hexadecimal 0x.., octal 0..). */
#include <arpa/inet.h>
#include <errno.h>
#include <string.h>

/* Strict a.b.c.d with decimal parts 0..255. */
static int pton4(const char *s, unsigned char out[4]) {
    int parts = 0;
    while (parts < 4) {
        if (*s < '0' || *s > '9') return 0;
        unsigned v = 0;
        int digits = 0;
        const char *start = s;
        while (*s >= '0' && *s <= '9') {
            v = v * 10 + (unsigned)(*s - '0');
            if (++digits > 3 || v > 255) return 0;
            s++;
        }
        if (digits > 1 && *start == '0') return 0;
        out[parts++] = (unsigned char)v;
        if (parts < 4) {
            if (*s != '.') return 0;
            s++;
        }
    }
    return *s == 0;
}

int inet_pton(int af, const char *restrict src, void *restrict dst) {
    if (af != AF_INET) { errno = EAFNOSUPPORT; return -1; }
    unsigned char b[4];
    if (!pton4(src, b)) return 0;
    memcpy(dst, b, 4);
    return 1;
}

const char *inet_ntop(int af, const void *restrict src, char *restrict dst, socklen_t size) {
    if (af != AF_INET) { errno = EAFNOSUPPORT; return NULL; }
    const unsigned char *b = src;
    char tmp[INET_ADDRSTRLEN];
    char *p = tmp;
    for (int i = 0; i < 4; i++) {
        unsigned v = b[i];
        if (v >= 100) *p++ = (char)('0' + v / 100);
        if (v >= 10) *p++ = (char)('0' + v / 10 % 10);
        *p++ = (char)('0' + v % 10);
        *p++ = i < 3 ? '.' : 0;
    }
    size_t len = (size_t)(p - tmp);
    if (len > size) { errno = ENOSPC; return NULL; }
    memcpy(dst, tmp, len);
    return dst;
}

/* One number of the historic syntax: decimal, 0x hex or 0 octal; returns end or NULL. */
static const char *num(const char *s, unsigned long *v) {
    unsigned long x = 0;
    int base = 10, any = 0;
    if (*s == '0') {
        base = 8;
        s++;
        any = 1;
        if (*s == 'x' || *s == 'X') { base = 16; s++; any = 0; }
    }
    for (;; s++) {
        int d;
        if (*s >= '0' && *s <= '9') d = *s - '0';
        else if (base == 16 && *s >= 'a' && *s <= 'f') d = *s - 'a' + 10;
        else if (base == 16 && *s >= 'A' && *s <= 'F') d = *s - 'A' + 10;
        else break;
        if (d >= base) return NULL;
        x = x * (unsigned long)base + (unsigned long)d;
        if (x > 0xffffffffUL) return NULL;
        any = 1;
    }
    if (!any) return NULL;
    *v = x;
    return s;
}

int inet_aton(const char *cp, struct in_addr *inp) {
    unsigned long p[4];
    int n = 0;
    const char *s = cp;
    for (;;) {
        if (n == 4) return 0;
        s = num(s, &p[n]);
        if (!s) return 0;
        n++;
        if (*s == '.') { s++; continue; }
        break;
    }
    if (*s && *s != ' ' && *s != '\t' && *s != '\n') return 0;
    unsigned long a;
    switch (n) {
    case 1: a = p[0]; break;
    case 2: if (p[0] > 255 || p[1] > 0xffffff) return 0; a = p[0] << 24 | p[1]; break;
    case 3: if (p[0] > 255 || p[1] > 255 || p[2] > 0xffff) return 0;
            a = p[0] << 24 | p[1] << 16 | p[2]; break;
    default: for (int i = 0; i < 4; i++) if (p[i] > 255) return 0;
             a = p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
    }
    if (inp) inp->s_addr = htonl((uint32_t)a);
    return 1;
}

in_addr_t inet_addr(const char *cp) {
    struct in_addr a;
    return inet_aton(cp, &a) ? a.s_addr : INADDR_NONE;
}

in_addr_t inet_network(const char *cp) {
    struct in_addr a;
    return inet_aton(cp, &a) ? ntohl(a.s_addr) : INADDR_NONE;
}

char *inet_ntoa(struct in_addr in) {
    static char buf[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &in, buf, sizeof buf);
    return buf;
}

/* Classful helpers (obsolete, kept for old programs). */
struct in_addr inet_makeaddr(in_addr_t net, in_addr_t host) {
    in_addr_t a;
    if (net < 128) a = net << 24 | (host & 0xffffff);
    else if (net < 65536) a = net << 16 | (host & 0xffff);
    else if (net < 16777216) a = net << 8 | (host & 0xff);
    else a = net | host;
    struct in_addr r = { htonl(a) };
    return r;
}
in_addr_t inet_lnaof(struct in_addr in) {
    in_addr_t a = ntohl(in.s_addr);
    return IN_CLASSA(a) ? a & 0xffffff : IN_CLASSB(a) ? a & 0xffff : a & 0xff;
}
in_addr_t inet_netof(struct in_addr in) {
    in_addr_t a = ntohl(in.s_addr);
    return IN_CLASSA(a) ? a >> 24 : IN_CLASSB(a) ? a >> 16 : a >> 8;
}
