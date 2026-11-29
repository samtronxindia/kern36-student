/* resolv.c - name resolution: /etc/hosts, a DNS stub resolver, getaddrinfo & friends.
 * Owned by networking; design notes in docs/network.md ("The resolver").
 *
 * Lookup order for a name: a numeric address (inet_aton forms), then /etc/hosts, then DNS.
 * The DNS part is a *stub* resolver (RFC 1034 5.3.1): it asks the recursive name servers
 * listed in /etc/resolv.conf (written by the dhcp client) one A query over UDP and follows
 * the CNAME chain in the answer (re-asking for the end of the chain when the server did not
 * include the A records). Per server and attempt it waits `timeout` seconds (default 5,
 * "options timeout:N attempts:N" in resolv.conf). A truncated answer (TC bit) is used as far
 * as it goes: there is no TCP fallback. Only IPv4 (A records); no DNSSEC, no caching.
 *
 * For tests the files can be redirected with the environment variables K36_RESOLV_CONF and
 * K36_HOSTS, and K36_DNS_PORT replaces port 53 (a fake server needs no privileges). */
#include <netdb.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/random.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

int h_errno;

#define MAXNS 3
#define MAXADDRS 16
#define MAXALIASES 8
#define MAXCNAME 8          /* CNAME hops followed */
#define DNS_PORT 53
#define DNS_MAXMSG 1232     /* our receive buffer; larger answers arrive truncated */

struct resconf {
    struct in_addr ns[MAXNS];
    int nns;
    int timeout_s, attempts;
    char search[6][256];
    int nsearch;
    int ndots;
};

/* The result of one lookup: canonical name, aliases (CNAME chain), addresses. */
struct lookup {
    char canon[256];
    char aliases[MAXALIASES][256];
    int naliases;
    struct in_addr addr[MAXADDRS];
    int naddr;
};

static const char *conf_path(void) {
    const char *p = getenv("K36_RESOLV_CONF");
    return p && *p ? p : "/etc/resolv.conf";
}
static const char *hosts_path(void) {
    const char *p = getenv("K36_HOSTS");
    return p && *p ? p : "/etc/hosts";
}

static unsigned short dns_port(void) {
    const char *p = getenv("K36_DNS_PORT");
    int v = p ? atoi(p) : 0;
    return v > 0 && v < 65536 ? (unsigned short)v : DNS_PORT;
}

static void read_conf(struct resconf *c) {
    memset(c, 0, sizeof *c);
    c->timeout_s = 5;
    c->attempts = 2;
    c->ndots = 1;
    FILE *f = fopen(conf_path(), "r");
    if (f) {
        char line[512];
        while (fgets(line, sizeof line, f)) {
            char *s = line, *w;
            while (*s == ' ' || *s == '\t') s++;
            if (*s == '#' || *s == ';') continue;
            w = strtok(s, " \t\r\n");
            if (!w) continue;
            if (!strcmp(w, "nameserver")) {
                char *a = strtok(NULL, " \t\r\n");
                struct in_addr in;
                if (a && c->nns < MAXNS && inet_pton(AF_INET, a, &in) == 1) c->ns[c->nns++] = in;
            } else if (!strcmp(w, "search") || !strcmp(w, "domain")) {
                c->nsearch = 0;
                char *d;
                while ((d = strtok(NULL, " \t\r\n")) && c->nsearch < 6) {
                    strncpy(c->search[c->nsearch], d, 255);
                    c->search[c->nsearch][255] = 0;
                    c->nsearch++;
                }
            } else if (!strcmp(w, "options")) {
                char *o;
                while ((o = strtok(NULL, " \t\r\n"))) {
                    if (!strncmp(o, "timeout:", 8)) c->timeout_s = atoi(o + 8);
                    else if (!strncmp(o, "attempts:", 9)) c->attempts = atoi(o + 9);
                    else if (!strncmp(o, "ndots:", 6)) c->ndots = atoi(o + 6);
                }
            }
        }
        fclose(f);
    }
    if (c->timeout_s < 1) c->timeout_s = 1;
    if (c->timeout_s > 30) c->timeout_s = 30;
    if (c->attempts < 1) c->attempts = 1;
    if (c->attempts > 5) c->attempts = 5;
    if (c->nns == 0) {                     /* glibc's default: a server on this machine */
        c->ns[0].s_addr = htonl(INADDR_LOOPBACK);
        c->nns = 1;
    }
}

/* ---- /etc/hosts ---------------------------------------------------------------------- */

/* Forward (name -> addresses) when name != NULL, reverse (addr -> name) otherwise. */
static int hosts_lookup(const char *name, const struct in_addr *addr, struct lookup *out) {
    FILE *f = fopen(hosts_path(), "r");
    if (!f) return 0;
    char line[1024];
    int found = 0;
    while (fgets(line, sizeof line, f)) {
        char *hash = strchr(line, '#');
        if (hash) *hash = 0;
        char *a = strtok(line, " \t\r\n");
        if (!a) continue;
        struct in_addr in;
        if (inet_pton(AF_INET, a, &in) != 1) continue;      /* IPv6 lines are skipped */
        char *names[1 + MAXALIASES];
        int nn = 0;
        char *n;
        while ((n = strtok(NULL, " \t\r\n")) && nn < 1 + MAXALIASES) names[nn++] = n;
        if (!nn) continue;
        int match = 0;
        if (name) {
            for (int i = 0; i < nn; i++) if (!strcasecmp(names[i], name)) match = 1;
        } else {
            match = in.s_addr == addr->s_addr;
        }
        if (!match) continue;
        if (!found) {
            strncpy(out->canon, names[0], 255);
            out->canon[255] = 0;
            for (int i = 1; i < nn && out->naliases < MAXALIASES; i++) {
                strncpy(out->aliases[out->naliases], names[i], 255);
                out->aliases[out->naliases++][255] = 0;
            }
        }
        if (out->naddr < MAXADDRS) out->addr[out->naddr++] = in;
        found = 1;
        if (!name) break;
    }
    fclose(f);
    return found;
}

/* ---- DNS messages (RFC 1035 section 4) -------------------------------------------------- */

/* Encode a dotted name as labels. Returns length or -1 (label > 63, name > 255, empty label). */
static int encode_name(const char *name, unsigned char *out, int cap) {
    int len = 0;
    const char *s = name;
    if (!*s || !strcmp(s, ".")) { if (cap < 1) return -1; out[0] = 0; return 1; }
    while (*s) {
        const char *dot = strchr(s, '.');
        int l = dot ? (int)(dot - s) : (int)strlen(s);
        if (l == 0 || l > 63) return -1;
        if (len + 1 + l + 1 > cap || len + 1 + l + 1 > 255) return -1;
        out[len++] = (unsigned char)l;
        memcpy(out + len, s, (size_t)l);
        len += l;
        s += l;
        if (*s == '.') { s++; if (!*s) break; }     /* trailing dot: absolute name */
    }
    out[len++] = 0;
    return len;
}

/* Decode a possibly compressed name at msg[*pos]; advances *pos past it. Bounded: at most
 * 128 compression jumps (loops in a hostile message end there), output <= 255 bytes. */
static int decode_name(const unsigned char *msg, int mlen, int *pos, char *out) {
    int p = *pos, o = 0, jumped = 0, jumps = 0;
    for (;;) {
        if (p >= mlen) return -1;
        unsigned l = msg[p];
        if ((l & 0xc0) == 0xc0) {
            if (p + 1 >= mlen || ++jumps > 128) return -1;
            int target = (int)(((l & 0x3f) << 8) | msg[p + 1]);
            if (!jumped) *pos = p + 2;
            jumped = 1;
            p = target;
            continue;
        }
        if (l & 0xc0) return -1;                 /* 0x40/0x80: reserved label types */
        p++;
        if (l == 0) break;
        if (p + (int)l > mlen || o + (int)l + 1 > 255) return -1;
        if (o) out[o++] = '.';
        memcpy(out + o, msg + p, l);
        o += (int)l;
        p += (int)l;
    }
    out[o] = 0;
    if (!jumped) *pos = p;
    return 0;
}

static unsigned rd16(const unsigned char *p) { return (unsigned)p[0] << 8 | p[1]; }

/* Build a query for `name` type A class IN with id; returns its length or -1. */
static int build_query(const char *name, unsigned id, unsigned char *q, int cap) {
    if (cap < 12 + 4) return -1;
    memset(q, 0, 12);
    q[0] = (unsigned char)(id >> 8);
    q[1] = (unsigned char)id;
    q[2] = 0x01;                 /* RD: recursion desired */
    q[5] = 1;                    /* QDCOUNT = 1 */
    int n = encode_name(name, q + 12, cap - 12 - 4);
    if (n < 0) return -1;
    int p = 12 + n;
    q[p++] = 0; q[p++] = 1;      /* QTYPE A */
    q[p++] = 0; q[p++] = 1;      /* QCLASS IN */
    return p;
}

/* Result codes of one DNS exchange. */
#define DR_OK 0          /* answer parsed (maybe with zero addresses: see lookup) */
#define DR_NXDOMAIN 1    /* the name does not exist (authoritative "no") */
#define DR_NODATA 2      /* the name exists but has no A record */
#define DR_SERVFAIL 3    /* try another server */
#define DR_TIMEOUT 4

/* Parse a response to our query for `qname`. Follows the CNAME chain inside the answer
 * section; fills out->canon (end of the chain), aliases, addresses. *want_more is set when
 * the chain ended in a CNAME whose A records were not included. */
static int parse_response(const unsigned char *m, int len, unsigned id, const char *qname,
                          struct lookup *out, char *next, int *want_more) {
    *want_more = 0;
    if (len < 12 || rd16(m) != id || !(m[2] & 0x80)) return -1;   /* not our answer */
    int opcode = (m[2] >> 3) & 0xf, rcode = m[3] & 0xf;
    if (opcode != 0) return -1;
    unsigned qd = rd16(m + 4), an = rd16(m + 6);
    int pos = 12;
    char nm[256];
    /* The question must be ours (RFC 5452: match id, name, type, class). */
    if (qd != 1) return rcode ? DR_SERVFAIL : -1;
    if (decode_name(m, len, &pos, nm) < 0 || pos + 4 > len) return -1;
    if (strcasecmp(nm, qname) || rd16(m + pos) != 1 || rd16(m + pos + 2) != 1) return -1;
    pos += 4;
    if (rcode == 3) return DR_NXDOMAIN;
    if (rcode != 0) return DR_SERVFAIL;
    char target[256];
    strcpy(target, qname);
    /* Collect the records first: CNAMEs may come in any order. */
    struct rr { char name[256]; unsigned type; char cname[256]; struct in_addr a; } *rrs;
    int nrr = 0;
    if (an > 64) an = 64;
    rrs = malloc(sizeof *rrs * (an ? an : 1));
    if (!rrs) return DR_SERVFAIL;
    for (unsigned i = 0; i < an; i++) {
        if (decode_name(m, len, &pos, rrs[nrr].name) < 0 || pos + 10 > len) break;
        unsigned type = rd16(m + pos), cls = rd16(m + pos + 2), rdlen = rd16(m + pos + 8);
        pos += 10;
        if (pos + (int)rdlen > len) break;
        int keep = 0;
        if (cls == 1 && type == 1 && rdlen == 4) {
            memcpy(&rrs[nrr].a, m + pos, 4);
            keep = 1;
        } else if (cls == 1 && type == 5) {
            int p2 = pos;
            if (decode_name(m, len, &p2, rrs[nrr].cname) == 0) keep = 1;
        }
        if (keep) { rrs[nrr].type = type; nrr++; }
        pos += (int)rdlen;
    }
    /* Follow the chain: qname -> CNAME -> ... -> A records. */
    for (int hop = 0; hop <= MAXCNAME; hop++) {
        int cname = -1;
        for (int i = 0; i < nrr; i++)
            if (rrs[i].type == 5 && !strcasecmp(rrs[i].name, target)) { cname = i; break; }
        if (cname < 0) break;
        if (out->naliases < MAXALIASES) strcpy(out->aliases[out->naliases++], target);
        strcpy(target, rrs[cname].cname);
    }
    for (int i = 0; i < nrr; i++)
        if (rrs[i].type == 1 && !strcasecmp(rrs[i].name, target) && out->naddr < MAXADDRS)
            out->addr[out->naddr++] = rrs[i].a;
    free(rrs);
    strcpy(out->canon, target);
    if (out->naddr) return DR_OK;
    if (strcasecmp(target, qname)) {          /* chain ended in a CNAME without A records */
        strcpy(next, target);
        *want_more = 1;
        return DR_OK;
    }
    return DR_NODATA;
}

static long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000;
}

/* Ask the configured servers about one name. */
static int dns_query(const struct resconf *c, const char *name, struct lookup *out, char *next,
                     int *want_more) {
    unsigned char q[300], ans[DNS_MAXMSG];
    unsigned short id;
    if (getrandom(&id, sizeof id, 0) != sizeof id) id = (unsigned short)(now_ms() ^ getpid());
    int qlen = build_query(name, id, q, sizeof q);
    if (qlen < 0) return DR_NXDOMAIN;          /* not a valid DNS name */
    int result = DR_TIMEOUT;
    for (int attempt = 0; attempt < c->attempts; attempt++) {
        for (int s = 0; s < c->nns; s++) {
            int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
            if (fd < 0) return DR_SERVFAIL;
            struct sockaddr_in sa;
            memset(&sa, 0, sizeof sa);
            sa.sin_family = AF_INET;
            sa.sin_port = htons(dns_port());
            sa.sin_addr = c->ns[s];
            /* connect(): only that server's answers are received, and an ICMP "port
             * unreachable" comes back as ECONNREFUSED instead of a timeout. */
            if (connect(fd, (struct sockaddr *)&sa, sizeof sa) < 0 || send(fd, q, (size_t)qlen, 0) != qlen) {
                close(fd);
                if (result == DR_TIMEOUT) result = DR_SERVFAIL;
                continue;
            }
            long deadline = now_ms() + c->timeout_s * 1000L;
            int r = -1;
            for (;;) {
                long left = deadline - now_ms();
                if (left <= 0) break;
                struct pollfd p = { fd, POLLIN, 0 };
                int pr = poll(&p, 1, (int)left);
                if (pr < 0 && errno == EINTR) continue;
                if (pr <= 0) break;
                ssize_t n = recv(fd, ans, sizeof ans, 0);
                if (n < 0) { if (errno == EINTR) continue; break; }   /* ECONNREFUSED ... */
                struct lookup tmp = *out;
                r = parse_response(ans, (int)n, id, name, &tmp, next, want_more);
                if (r < 0) continue;              /* stray or forged packet: keep waiting */
                *out = tmp;
                break;
            }
            close(fd);
            if (r == DR_OK || r == DR_NXDOMAIN || r == DR_NODATA) return r;
            if (r == DR_SERVFAIL) result = DR_SERVFAIL;
        }
    }
    return result;
}

/* Full resolution of one fully qualified name: DNS with CNAME re-queries. */
static int dns_resolve(const struct resconf *c, const char *name, struct lookup *out) {
    char cur[256], next[256];
    strncpy(cur, name, 255);
    cur[255] = 0;
    for (int hop = 0; hop <= MAXCNAME; hop++) {
        int more = 0;
        int r = dns_query(c, cur, out, next, &more);
        if (r != DR_OK) return r;
        if (!more) return DR_OK;
        strcpy(cur, next);
    }
    return DR_SERVFAIL;                          /* CNAME chain too long */
}

/* name -> addresses: numeric, hosts, DNS (with the search list for short names).
 * Returns 0 or an EAI_* code; sets h_errno. */
static int resolve(const char *name, struct lookup *out) {
    memset(out, 0, sizeof *out);
    struct in_addr a;
    if (inet_aton(name, &a)) {
        strncpy(out->canon, name, 255);
        out->addr[0] = a;
        out->naddr = 1;
        return 0;
    }
    if (strlen(name) > 253) { h_errno = HOST_NOT_FOUND; return EAI_NONAME; }
    if (hosts_lookup(name, NULL, out)) return 0;
    struct resconf c;
    read_conf(&c);
    int dots = 0;
    for (const char *s = name; *s; s++) dots += *s == '.';
    int absolute = name[0] && name[strlen(name) - 1] == '.';
    int r = DR_NXDOMAIN;
    /* Names with at least ndots dots are tried as they are first (resolv.conf(5)). */
    if (absolute || dots >= c.ndots) {
        r = dns_resolve(&c, name, out);
        if (r == DR_OK) return 0;
    }
    if (!absolute) {
        for (int i = 0; i < c.nsearch; i++) {
            char fq[512];
            snprintf(fq, sizeof fq, "%s.%s", name, c.search[i]);
            memset(out, 0, sizeof *out);
            int r2 = dns_resolve(&c, fq, out);
            if (r2 == DR_OK) return 0;
            if (r2 != DR_NXDOMAIN) r = r2;      /* a timeout says more than "no such name" */
        }
        if (dots < c.ndots) {
            memset(out, 0, sizeof *out);
            int r2 = dns_resolve(&c, name, out);
            if (r2 == DR_OK) return 0;
            r = r2;
        }
    }
    switch (r) {
    case DR_NODATA: h_errno = NO_DATA; return EAI_NODATA;
    case DR_NXDOMAIN: h_errno = HOST_NOT_FOUND; return EAI_NONAME;
    case DR_TIMEOUT: h_errno = TRY_AGAIN; return EAI_AGAIN;
    default: h_errno = NO_RECOVERY; return EAI_FAIL;
    }
}

/* ---- services and protocols (a small built-in table instead of /etc/services) ---------- */

static const struct { const char *name; int port; int tcp, udp; } services[] = {
    { "echo", 7, 1, 1 }, { "discard", 9, 1, 1 }, { "daytime", 13, 1, 1 }, { "ftp", 21, 1, 0 },
    { "ssh", 22, 1, 0 }, { "telnet", 23, 1, 0 }, { "smtp", 25, 1, 0 }, { "domain", 53, 1, 1 },
    { "bootps", 67, 0, 1 }, { "bootpc", 68, 0, 1 }, { "tftp", 69, 0, 1 }, { "http", 80, 1, 0 },
    { "www", 80, 1, 0 }, { "pop3", 110, 1, 0 }, { "ntp", 123, 0, 1 }, { "imap", 143, 1, 0 },
    { "https", 443, 1, 0 }, { "http-alt", 8080, 1, 0 },
};
#define NSERV (int)(sizeof services / sizeof services[0])

static int service_port(const char *name, int socktype, int *port) {
    for (int i = 0; i < NSERV; i++) {
        if (strcmp(services[i].name, name)) continue;
        if (socktype == SOCK_STREAM && !services[i].tcp) continue;
        if (socktype == SOCK_DGRAM && !services[i].udp) continue;
        *port = services[i].port;
        return 0;
    }
    return -1;
}

struct servent *getservbyname(const char *name, const char *proto) {
    static struct servent se;
    static char *noalias[1] = { 0 };
    int st = !proto ? 0 : !strcmp(proto, "tcp") ? SOCK_STREAM : !strcmp(proto, "udp") ? SOCK_DGRAM : -1;
    int port;
    if (st < 0 || service_port(name, st, &port) < 0) return NULL;
    se.s_name = (char *)name;
    se.s_aliases = noalias;
    se.s_port = htons((uint16_t)port);
    se.s_proto = (char *)(proto ? proto : "tcp");
    return &se;
}

struct servent *getservbyport(int port, const char *proto) {
    static struct servent se;
    static char *noalias[1] = { 0 };
    for (int i = 0; i < NSERV; i++) {
        if (htons((uint16_t)services[i].port) != (uint16_t)port) continue;
        if (proto && !strcmp(proto, "tcp") && !services[i].tcp) continue;
        if (proto && !strcmp(proto, "udp") && !services[i].udp) continue;
        se.s_name = (char *)services[i].name;
        se.s_aliases = noalias;
        se.s_port = port;
        se.s_proto = (char *)(proto ? proto : services[i].tcp ? "tcp" : "udp");
        return &se;
    }
    return NULL;
}

static struct protoent *proto_entry(int i) {
    static char *noalias[1] = { 0 };
    static struct protoent pe;
    static const struct { const char *n; int p; } t[] = {
        { "ip", 0 }, { "icmp", 1 }, { "tcp", 6 }, { "udp", 17 }, { "raw", 255 } };
    if (i < 0 || i >= 5) return NULL;
    pe.p_name = (char *)t[i].n;
    pe.p_aliases = noalias;
    pe.p_proto = t[i].p;
    return &pe;
}
struct protoent *getprotobyname(const char *name) {
    struct protoent *p;
    for (int i = 0; (p = proto_entry(i)); i++) if (!strcmp(p->p_name, name)) return p;
    return NULL;
}
struct protoent *getprotobynumber(int proto) {
    struct protoent *p;
    for (int i = 0; (p = proto_entry(i)); i++) if (p->p_proto == proto) return p;
    return NULL;
}

/* ---- getaddrinfo ------------------------------------------------------------------------ */

const char *gai_strerror(int err) {
    switch (err) {
    case 0: return "Success";
    case EAI_BADFLAGS: return "Bad value for ai_flags";
    case EAI_NONAME: return "Name or service not known";
    case EAI_AGAIN: return "Temporary failure in name resolution";
    case EAI_FAIL: return "Non-recoverable failure in name resolution";
    case EAI_NODATA: return "No address associated with hostname";
    case EAI_FAMILY: return "ai_family not supported";
    case EAI_SOCKTYPE: return "ai_socktype not supported";
    case EAI_SERVICE: return "Servname not supported for ai_socktype";
    case EAI_MEMORY: return "Memory allocation failure";
    case EAI_SYSTEM: return "System error";
    case EAI_OVERFLOW: return "Argument buffer overflow";
    default: return "Unknown error";
    }
}

void freeaddrinfo(struct addrinfo *ai) {
    while (ai) {
        struct addrinfo *n = ai->ai_next;
        free(ai->ai_canonname);
        free(ai);                 /* ai_addr lives in the same allocation */
        ai = n;
    }
}

int getaddrinfo(const char *restrict node, const char *restrict service,
                const struct addrinfo *restrict hints, struct addrinfo **restrict res) {
    int flags = hints ? hints->ai_flags : 0;
    int family = hints ? hints->ai_family : AF_UNSPEC;
    int socktype = hints ? hints->ai_socktype : 0;
    int protocol = hints ? hints->ai_protocol : 0;
    *res = NULL;
    if (flags & ~(AI_PASSIVE | AI_CANONNAME | AI_NUMERICHOST | AI_V4MAPPED | AI_ALL |
                  AI_ADDRCONFIG | AI_NUMERICSERV)) return EAI_BADFLAGS;
    if (!node && !service) return EAI_NONAME;
    if ((flags & AI_CANONNAME) && !node) return EAI_BADFLAGS;
    if (family != AF_UNSPEC && family != AF_INET) return EAI_FAMILY;
    if (socktype != 0 && socktype != SOCK_STREAM && socktype != SOCK_DGRAM && socktype != SOCK_RAW)
        return EAI_SOCKTYPE;

    int port = 0;
    if (service && *service) {
        char *end;
        long v = strtol(service, &end, 10);
        if (!*end) {
            if (v < 0 || v > 65535) return EAI_SERVICE;
            port = (int)v;
        } else {
            if (flags & AI_NUMERICSERV) return EAI_NONAME;
            if (socktype == SOCK_RAW) return EAI_SERVICE;
            if (service_port(service, socktype, &port) < 0) return EAI_SERVICE;
        }
    }

    struct lookup lk;
    memset(&lk, 0, sizeof lk);
    if (!node) {
        lk.addr[0].s_addr = htonl((flags & AI_PASSIVE) ? INADDR_ANY : INADDR_LOOPBACK);
        lk.naddr = 1;
    } else {
        struct in_addr a;
        if (inet_aton(node, &a)) {
            lk.addr[0] = a;
            lk.naddr = 1;
            strncpy(lk.canon, node, 255);
        } else if (flags & AI_NUMERICHOST) {
            return EAI_NONAME;
        } else {
            int r = resolve(node, &lk);
            if (r) return r;
        }
    }

    static const struct { int type, proto; } kinds[] = {
        { SOCK_STREAM, IPPROTO_TCP }, { SOCK_DGRAM, IPPROTO_UDP }, { SOCK_RAW, 0 } };
    struct addrinfo *head = NULL, **tail = &head;
    for (int i = 0; i < lk.naddr; i++) {
        for (int k = 0; k < 3; k++) {
            if (socktype ? kinds[k].type != socktype : kinds[k].type == SOCK_RAW) continue;
            int proto = kinds[k].type == SOCK_RAW ? protocol : kinds[k].proto;
            if (protocol && kinds[k].type != SOCK_RAW && protocol != kinds[k].proto) continue;
            struct addrinfo *ai = calloc(1, sizeof *ai + sizeof(struct sockaddr_in));
            if (!ai) { freeaddrinfo(head); return EAI_MEMORY; }
            struct sockaddr_in *sa = (struct sockaddr_in *)(ai + 1);
            sa->sin_family = AF_INET;
            sa->sin_port = htons((uint16_t)port);
            sa->sin_addr = lk.addr[i];
            ai->ai_family = AF_INET;
            ai->ai_socktype = kinds[k].type;
            ai->ai_protocol = proto;
            ai->ai_addrlen = sizeof *sa;
            ai->ai_addr = (struct sockaddr *)sa;
            if ((flags & AI_CANONNAME) && !head) {
                ai->ai_canonname = strdup(lk.canon[0] ? lk.canon : node);
                if (!ai->ai_canonname) { free(ai); freeaddrinfo(head); return EAI_MEMORY; }
            }
            *tail = ai;
            tail = &ai->ai_next;
        }
    }
    if (!head) return EAI_SOCKTYPE;
    *res = head;
    return 0;
}

int getnameinfo(const struct sockaddr *restrict sa, socklen_t salen, char *restrict host,
                socklen_t hostlen, char *restrict serv, socklen_t servlen, int flags) {
    if (!sa || sa->sa_family != AF_INET || salen < sizeof(struct sockaddr_in)) return EAI_FAMILY;
    const struct sockaddr_in *in = (const struct sockaddr_in *)sa;
    if (host && hostlen) {
        struct lookup lk;
        memset(&lk, 0, sizeof lk);
        int named = 0;
        if (!(flags & NI_NUMERICHOST) && hosts_lookup(NULL, &in->sin_addr, &lk)) {
            if (strlen(lk.canon) >= hostlen) return EAI_OVERFLOW;
            strcpy(host, lk.canon);
            named = 1;
        }
        if (!named) {
            if (flags & NI_NAMEREQD) return EAI_NONAME;
            if (!inet_ntop(AF_INET, &in->sin_addr, host, hostlen)) return EAI_OVERFLOW;
        }
    }
    if (serv && servlen) {
        struct servent *se = (flags & NI_NUMERICSERV) ? NULL
                           : getservbyport(in->sin_port, (flags & NI_DGRAM) ? "udp" : "tcp");
        int n = se ? snprintf(serv, servlen, "%s", se->s_name)
                   : snprintf(serv, servlen, "%u", ntohs(in->sin_port));
        if (n < 0 || (socklen_t)n >= servlen) return EAI_OVERFLOW;
    }
    return 0;
}

/* ---- gethostbyname (one static result, like every libc) --------------------------------- */

static struct {
    struct hostent he;
    struct lookup lk;
    char *aliases[MAXALIASES + 1];
    char *addrs[MAXADDRS + 1];
} hb;

static struct hostent *fill_hostent(void) {
    hb.he.h_name = hb.lk.canon;
    for (int i = 0; i < hb.lk.naliases; i++) hb.aliases[i] = hb.lk.aliases[i];
    hb.aliases[hb.lk.naliases] = NULL;
    for (int i = 0; i < hb.lk.naddr; i++) hb.addrs[i] = (char *)&hb.lk.addr[i];
    hb.addrs[hb.lk.naddr] = NULL;
    hb.he.h_aliases = hb.aliases;
    hb.he.h_addr_list = hb.addrs;
    hb.he.h_addrtype = AF_INET;
    hb.he.h_length = 4;
    return &hb.he;
}

struct hostent *gethostbyname(const char *name) {
    if (!name) { h_errno = HOST_NOT_FOUND; return NULL; }
    if (resolve(name, &hb.lk)) return NULL;
    if (!hb.lk.naddr) { h_errno = NO_DATA; return NULL; }
    return fill_hostent();
}

/* Reverse lookups use /etc/hosts only (no PTR queries). */
struct hostent *gethostbyaddr(const void *addr, socklen_t len, int type) {
    if (type != AF_INET || len != 4) { h_errno = NO_RECOVERY; return NULL; }
    memset(&hb.lk, 0, sizeof hb.lk);
    struct in_addr a;
    memcpy(&a, addr, 4);
    if (!hosts_lookup(NULL, &a, &hb.lk)) { h_errno = HOST_NOT_FOUND; return NULL; }
    return fill_hostent();
}

const char *hstrerror(int err) {
    switch (err) {
    case 0: return "Resolver Error 0 (no error)";
    case HOST_NOT_FOUND: return "Unknown host";
    case TRY_AGAIN: return "Host name lookup failure";
    case NO_RECOVERY: return "Unknown server error";
    case NO_DATA: return "No address associated with name";
    default: return "Unknown resolver error";
    }
}

void herror(const char *s) {
    if (s && *s) fprintf(stderr, "%s: %s\n", s, hstrerror(h_errno));
    else fprintf(stderr, "%s\n", hstrerror(h_errno));
}
