/* dhcp - DHCP client (RFC 2131 / RFC 2132): configures an interface's address, netmask,
 * default route and /etc/resolv.conf, then stays in the background to renew the lease.
 *
 *   dhcp [-n] [-q] [-t SECONDS] [IFACE]      (default IFACE eth0, timeout 10 s)
 *     -n   do not stay in the background: exit after the first lease (no renewal)
 *     -q   quiet (only errors)
 *     -t   give up after SECONDS without a lease (exit status 1): boot never hangs
 *     -r   release: tell the server we are done, unconfigure the interface, stop the daemon
 *
 * The exchange: DISCOVER (broadcast) -> OFFER -> REQUEST (broadcast, naming the server)
 * -> ACK. Retransmissions back off 1, 2, 4, 8 s (RFC 2131 4.1, without the random jitter).
 * The background process renews at T1 = lease/2 by unicast to the server, rebinds by
 * broadcast at T2 = 7/8 lease, and starts again from DISCOVER when the lease runs out.
 * Needs root (port 68, interface configuration). The daemon's pid is in /var/run/dhcp.IFACE.pid
 * and it logs to /var/log/dhcp.log. Owned by networking; see docs/network.md. */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <net/route.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define DHCPDISCOVER 1
#define DHCPOFFER 2
#define DHCPREQUEST 3
#define DHCPDECLINE 4
#define DHCPACK 5
#define DHCPNAK 6
#define DHCPRELEASE 7

struct dhcp_msg {
    uint8_t op, htype, hlen, hops;
    uint32_t xid;
    uint16_t secs, flags;
    uint32_t ciaddr, yiaddr, siaddr, giaddr;
    uint8_t chaddr[16];
    char sname[64];
    char file[128];
    uint8_t options[312];
} __attribute__((packed));

struct lease {
    struct in_addr addr, mask, router, server, dns[3];
    int ndns;
    char domain[128];
    uint32_t lease_s, t1_s, t2_s;
};

static volatile sig_atomic_t stop;      /* SIGTERM: the daemon gives the address back */
static void on_term(int s) { (void)s; stop = 1; }

static const char *ifname = "eth0";
static int quiet, sock = -1, daemonized;
static uint8_t mac[6];
static uint32_t xid;

static void logmsg(const char *fmt, ...) {
    if (quiet && !daemonized) return;
    va_list ap;
    va_start(ap, fmt);
    char line[256];
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (daemonized) {
        FILE *f = fopen("/var/log/dhcp.log", "a");
        if (f) { fprintf(f, "dhcp[%d]: %s\n", getpid(), line); fclose(f); }
    } else {
        printf("dhcp: %s\n", line);
        fflush(stdout);
    }
}

static long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000;
}

static int ifreq_ioctl(unsigned long req, struct ifreq *r) {
    memset(r->ifr_name, 0, IFNAMSIZ);
    strncpy(r->ifr_name, ifname, IFNAMSIZ - 1);
    return ioctl(sock, req, r);
}

static int set_addr(unsigned long req, struct in_addr a) {
    struct ifreq r;
    memset(&r, 0, sizeof r);
    struct sockaddr_in *s = (struct sockaddr_in *)&r.ifr_addr;
    s->sin_family = AF_INET;
    s->sin_addr = a;
    return ifreq_ioctl(req, &r);
}

static int default_route(int add, struct in_addr gw) {
    struct rtentry rt;
    memset(&rt, 0, sizeof rt);
    struct sockaddr_in *d = (struct sockaddr_in *)&rt.rt_dst, *g = (struct sockaddr_in *)&rt.rt_gateway,
                       *m = (struct sockaddr_in *)&rt.rt_genmask;
    d->sin_family = g->sin_family = m->sin_family = AF_INET;
    g->sin_addr = gw;
    rt.rt_flags = RTF_UP | (gw.s_addr ? RTF_GATEWAY : 0);
    rt.rt_dev = (char *)ifname;
    return ioctl(sock, add ? SIOCADDRT : SIOCDELRT, &rt);
}

/* ---- messages ------------------------------------------------------------------------- */

static uint8_t *opt(uint8_t *p, uint8_t code, const void *data, uint8_t len) {
    *p++ = code;
    *p++ = len;
    memcpy(p, data, len);
    return p + len;
}

static int build(struct dhcp_msg *m, int type, struct in_addr ciaddr, struct in_addr req,
                 struct in_addr server) {
    memset(m, 0, sizeof *m);
    m->op = 1;
    m->htype = 1;
    m->hlen = 6;
    m->xid = xid;
    /* Without an address we ask the server to broadcast its answers (RFC 2131 4.1). */
    m->flags = ciaddr.s_addr ? 0 : htons(0x8000);
    m->ciaddr = ciaddr.s_addr;
    memcpy(m->chaddr, mac, 6);
    uint8_t *p = m->options;
    static const uint8_t cookie[4] = { 99, 130, 83, 99 };
    memcpy(p, cookie, 4);
    p += 4;
    uint8_t t = (uint8_t)type;
    p = opt(p, 53, &t, 1);
    uint8_t cid[7] = { 1 };
    memcpy(cid + 1, mac, 6);
    p = opt(p, 61, cid, 7);
    if (req.s_addr) p = opt(p, 50, &req.s_addr, 4);
    if (server.s_addr) p = opt(p, 54, &server.s_addr, 4);
    if (type == DHCPDISCOVER || type == DHCPREQUEST) {
        static const uint8_t params[] = { 1, 3, 6, 15, 28, 51, 54, 58, 59 };
        p = opt(p, 55, params, sizeof params);
        char host[64] = "";
        FILE *f = fopen("/etc/hostname", "r");
        if (f) {
            if (fgets(host, sizeof host, f)) host[strcspn(host, "\r\n")] = 0;
            fclose(f);
        }
        if (host[0]) p = opt(p, 12, host, (uint8_t)strlen(host));
    }
    *p++ = 255;
    int len = (int)(p - (uint8_t *)m);
    return len < 300 ? 300 : len;                     /* BOOTP minimum */
}

static int send_msg(struct dhcp_msg *m, int len, struct in_addr to) {
    struct sockaddr_in d;
    memset(&d, 0, sizeof d);
    d.sin_family = AF_INET;
    d.sin_port = htons(67);
    d.sin_addr = to;
    return sendto(sock, m, (size_t)len, 0, (struct sockaddr *)&d, sizeof d) < 0 ? -1 : 0;
}

/* Parse a reply; returns its message type or -1. */
static int parse(const struct dhcp_msg *m, int len, struct lease *l) {
    if (len < 240 || m->op != 2 || m->xid != xid || memcmp(m->chaddr, mac, 6)) return -1;
    const uint8_t *p = m->options, *end = (const uint8_t *)m + len;
    if (p[0] != 99 || p[1] != 130 || p[2] != 83 || p[3] != 99) return -1;
    p += 4;
    int type = -1;
    memset(l, 0, sizeof *l);
    l->addr.s_addr = m->yiaddr;
    while (p < end && *p != 255) {
        if (*p == 0) { p++; continue; }
        if (p + 2 > end || p + 2 + p[1] > end) break;
        uint8_t code = p[0], n = p[1];
        const uint8_t *v = p + 2;
        uint32_t x;
        switch (code) {
        case 53: if (n >= 1) type = v[0]; break;
        case 1: if (n >= 4) memcpy(&l->mask, v, 4); break;
        case 3: if (n >= 4) memcpy(&l->router, v, 4); break;
        case 6: for (int i = 0; i + 4 <= n && l->ndns < 3; i += 4) memcpy(&l->dns[l->ndns++], v + i, 4); break;
        case 15: { int k = n < 127 ? n : 127; memcpy(l->domain, v, (size_t)k); l->domain[k] = 0; break; }
        case 51: if (n >= 4) { memcpy(&x, v, 4); l->lease_s = ntohl(x); } break;
        case 54: if (n >= 4) memcpy(&l->server, v, 4); break;
        case 58: if (n >= 4) { memcpy(&x, v, 4); l->t1_s = ntohl(x); } break;
        case 59: if (n >= 4) { memcpy(&x, v, 4); l->t2_s = ntohl(x); } break;
        }
        p += 2 + n;
    }
    for (char *c = l->domain; *c; c++) if (*c < ' ' || *c > '~') *c = 0;   /* sanitize */
    return type;
}

/* Send m (to `to`) and wait for a reply of one of the wanted types, retransmitting with
 * backoff 1, 2, 4, 8 ... s until deadline_ms. Returns the type or -1 on timeout. */
static int exchange(struct dhcp_msg *m, int len, struct in_addr to, int want1, int want2,
                    struct lease *out, long deadline_ms) {
    long wait = 1000;
    while (now_ms() < deadline_ms && !stop) {
        if (send_msg(m, len, to) < 0) {
            if (errno == ENETUNREACH || errno == ENETDOWN) { sleep(1); continue; }
            logmsg("send: %s", strerror(errno));
            return -1;
        }
        long until = now_ms() + wait;
        if (until > deadline_ms) until = deadline_ms;
        for (;;) {
            long left = until - now_ms();
            if (left <= 0) break;
            struct pollfd p = { sock, POLLIN, 0 };
            int r = poll(&p, 1, (int)left);
            if (stop) return -1;
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) break;
            struct dhcp_msg reply;
            ssize_t n = recv(sock, &reply, sizeof reply, 0);
            if (n < 0) continue;
            int t = parse(&reply, (int)n, out);
            if (t == want1 || t == want2) return t;
        }
        if (wait < 8000) wait *= 2;
    }
    return -1;
}

static void write_resolv(const struct lease *l) {
    if (!l->ndns) return;
    FILE *f = fopen("/etc/resolv.conf.tmp", "w");
    if (!f) return;
    fprintf(f, "# written by dhcp for %s\n", ifname);
    if (l->domain[0]) fprintf(f, "search %s\n", l->domain);
    for (int i = 0; i < l->ndns; i++) fprintf(f, "nameserver %s\n", inet_ntoa(l->dns[i]));
    fclose(f);
    chmod("/etc/resolv.conf.tmp", 0644);
    rename("/etc/resolv.conf.tmp", "/etc/resolv.conf");
}

static struct lease cur;
static int configured;

static int apply(const struct lease *l) {
    if (!l->mask.s_addr) {                            /* no option 1: classful default */
        uint32_t a = ntohl(l->addr.s_addr);
        ((struct lease *)l)->mask.s_addr = htonl(a < 0x80000000u ? 0xff000000u : a < 0xc0000000u ? 0xffff0000u : 0xffffff00u);
    }
    if (configured && cur.router.s_addr) default_route(0, cur.router);
    if (set_addr(SIOCSIFADDR, l->addr) < 0 || set_addr(SIOCSIFNETMASK, l->mask) < 0) {
        logmsg("cannot configure %s: %s", ifname, strerror(errno));
        return -1;
    }
    if (l->router.s_addr) {
        if (default_route(1, l->router) < 0 && errno != EEXIST)
            logmsg("cannot add the default route: %s", strerror(errno));
    }
    write_resolv(l);
    char a[16], m[16], g[16];
    inet_ntop(AF_INET, &l->addr, a, sizeof a);
    inet_ntop(AF_INET, &l->mask, m, sizeof m);
    inet_ntop(AF_INET, &l->router, g, sizeof g);
    logmsg("%s: %s netmask %s gateway %s, lease %u s%s%s", ifname, a, m, l->router.s_addr ? g : "none",
           l->lease_s, l->ndns ? ", dns " : "", l->ndns ? inet_ntoa(l->dns[0]) : "");
    cur = *l;
    configured = 1;
    return 0;
}

static void unconfigure(void) {
    if (!configured) return;
    if (cur.router.s_addr) default_route(0, cur.router);
    struct in_addr zero = { 0 };
    set_addr(SIOCSIFADDR, zero);
    configured = 0;
}

/* DISCOVER ... ACK. 0 with the lease applied, -1 on timeout. */
static int acquire(long deadline_ms) {
    struct dhcp_msg m;
    struct in_addr zero = { 0 }, bcast = { INADDR_BROADCAST };
    while (now_ms() < deadline_ms) {
        getrandom(&xid, sizeof xid, 0);
        int len = build(&m, DHCPDISCOVER, zero, zero, zero);
        struct lease offer, ack;
        if (exchange(&m, len, bcast, DHCPOFFER, -1, &offer, deadline_ms) != DHCPOFFER) return -1;
        if (!offer.server.s_addr || !offer.addr.s_addr) continue;
        len = build(&m, DHCPREQUEST, zero, offer.addr, offer.server);
        int t = exchange(&m, len, bcast, DHCPACK, DHCPNAK, &ack, deadline_ms);
        if (t == DHCPNAK) { logmsg("server said NAK; starting over"); continue; }
        if (t != DHCPACK) return -1;
        if (!ack.addr.s_addr) ack.addr = offer.addr;
        if (!ack.server.s_addr) ack.server = offer.server;
        return apply(&ack);
    }
    return -1;
}

static void lease_times(struct lease *l) {
    if (l->lease_s == 0) l->lease_s = 3600;
    if (l->lease_s == 0xffffffffu) l->lease_s = 0x7fffffff;  /* infinite */
    if (!l->t1_s || l->t1_s >= l->lease_s) l->t1_s = l->lease_s / 2;
    if (!l->t2_s || l->t2_s >= l->lease_s || l->t2_s <= l->t1_s) l->t2_s = l->lease_s / 8 * 7;
}


static void sleep_until(long t_ms) {
    while (!stop) {
        long left = t_ms - now_ms();
        if (left <= 0) return;
        struct timespec ts = { left / 1000, (left % 1000) * 1000000L };
        nanosleep(&ts, NULL);
    }
}

/* The background part: renew, rebind, start over when the lease is lost. */
static void daemon_loop(void) {
    for (;;) {
        lease_times(&cur);
        long start = now_ms();
        long t1 = start + (long)cur.t1_s * 1000, t2 = start + (long)cur.t2_s * 1000,
             end = start + (long)cur.lease_s * 1000;
        sleep_until(t1);
        if (stop) break;
        struct dhcp_msg m;
        struct lease ack;
        struct in_addr zero = { 0 }, bcast = { INADDR_BROADCAST };
        int t = -1;
        getrandom(&xid, sizeof xid, 0);
        /* RENEWING: unicast to the server that gave the lease (ciaddr set, no option 50) */
        int len = build(&m, DHCPREQUEST, cur.addr, zero, zero);
        t = exchange(&m, len, cur.server, DHCPACK, DHCPNAK, &ack, t2);
        if (t != DHCPACK && t != DHCPNAK && !stop) {
            /* REBINDING: any server, by broadcast */
            t = exchange(&m, len, bcast, DHCPACK, DHCPNAK, &ack, end);
        }
        if (stop) break;
        if (t == DHCPACK) {
            if (!ack.server.s_addr) ack.server = cur.server;
            if (!ack.addr.s_addr) ack.addr = cur.addr;
            if (ack.addr.s_addr != cur.addr.s_addr || ack.router.s_addr != cur.router.s_addr) apply(&ack);
            else { cur.lease_s = ack.lease_s; cur.t1_s = ack.t1_s; cur.t2_s = ack.t2_s; write_resolv(&ack); }
            logmsg("lease renewed (%u s)", cur.lease_s);
            continue;
        }
        logmsg("lease lost; starting over");
        unconfigure();
        while (!stop && acquire(now_ms() + 60000) < 0) {}
        if (stop) break;
    }
    unconfigure();
    logmsg("stopped");
}

static void pidfile(char *buf, size_t cap) { snprintf(buf, cap, "/var/run/dhcp.%s.pid", ifname); }

static int release(void) {
    char pf[64];
    pidfile(pf, sizeof pf);
    FILE *f = fopen(pf, "r");
    int pid = 0;
    if (f) { if (fscanf(f, "%d", &pid) != 1) pid = 0; fclose(f); }
    if (pid > 0 && kill(pid, SIGTERM) == 0) {
        printf("dhcp: stopped the daemon (pid %d) for %s\n", pid, ifname);
        unlink(pf);
        return 0;
    }
    printf("dhcp: no daemon for %s\n", ifname);
    return 1;
}

int main(int argc, char **argv) {
    int nodaemon = 0, do_release = 0;
    long timeout_s = 10;
    int c;
    while ((c = getopt(argc, argv, "nqrt:")) != -1) {
        switch (c) {
        case 'n': nodaemon = 1; break;
        case 'q': quiet = 1; break;
        case 'r': do_release = 1; break;
        case 't': timeout_s = atol(optarg); break;
        default:
            fprintf(stderr, "usage: dhcp [-n] [-q] [-r] [-t seconds] [interface]\n");
            return 2;
        }
    }
    if (optind < argc) ifname = argv[optind];
    if (do_release) return release();
    sock = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (sock < 0) { perror("dhcp: socket"); return 1; }
    struct ifreq r;
    memset(&r, 0, sizeof r);
    if (ifreq_ioctl(SIOCGIFHWADDR, &r) < 0) {
        fprintf(stderr, "dhcp: %s: %s\n", ifname, errno == ENODEV ? "no such interface" : strerror(errno));
        return 1;
    }
    memcpy(mac, r.ifr_hwaddr.sa_data, 6);
    if (ifreq_ioctl(SIOCGIFFLAGS, &r) == 0 && !(r.ifr_flags & IFF_UP)) {
        r.ifr_flags |= IFF_UP;
        if (ifreq_ioctl(SIOCSIFFLAGS, &r) < 0) { perror("dhcp: bring the interface up"); return 1; }
    }
    int one = 1;
    setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &one, sizeof one);
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in me;
    memset(&me, 0, sizeof me);
    me.sin_family = AF_INET;
    me.sin_port = htons(68);
    if (bind(sock, (struct sockaddr *)&me, sizeof me) < 0) {
        perror("dhcp: bind to port 68 (root only)");
        return 1;
    }
    if (acquire(now_ms() + timeout_s * 1000) < 0) {
        fprintf(stderr, "dhcp: %s: no lease after %ld s\n", ifname, timeout_s);
        return 1;
    }
    if (nodaemon) return 0;
    pid_t pid = fork();
    if (pid < 0) { perror("dhcp: fork"); return 0; }
    if (pid > 0) return 0;                           /* the parent: boot continues */
    setsid();
    int dn = open("/dev/null", O_RDWR);
    if (dn >= 0) { dup2(dn, 0); dup2(dn, 1); dup2(dn, 2); if (dn > 2) close(dn); }
    daemonized = 1;
    char pf[64];
    pidfile(pf, sizeof pf);
    mkdir("/var/run", 0755);
    mkdir("/var/log", 0755);
    FILE *f = fopen(pf, "w");
    if (f) { fprintf(f, "%d\n", getpid()); fclose(f); }
    /* A first line, so that /var/log/dhcp.log exists as soon as the daemon runs: without it
     * the file appeared only at the first renewal, half a lease later. */
    logmsg("daemon started for %s, lease %u s", ifname, cur.lease_s);
    signal(SIGTERM, on_term);
    signal(SIGHUP, SIG_IGN);
    daemon_loop();
    unlink(pf);
    return 0;
}
