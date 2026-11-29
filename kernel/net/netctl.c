/* Interface and route configuration (the Linux SIOC* ioctls, issued on any AF_INET socket)
 * and k36_netinfo(2), the text interface netstat/ifconfig/route/arp read.
 * Reading is allowed to every user; changes need root (docs/security.md). */
#include "net_internal.h"
#include <kernel/mm.h>
#include <kernel/net_info.h>
#include <kernel/printk.h>
#include <kernel/proc.h>
#include <kernel/string.h>
#include <kernel/syscall.h>
#include <kernel/uaccess.h>
#include <stdarg.h>

#define SIOCADDRT 0x890B
#define SIOCDELRT 0x890C
#define SIOCGIFNAME 0x8910
#define SIOCGIFCONF 0x8912
#define SIOCGIFFLAGS 0x8913
#define SIOCSIFFLAGS 0x8914
#define SIOCGIFADDR 0x8915
#define SIOCSIFADDR 0x8916
#define SIOCGIFDSTADDR 0x8917
#define SIOCGIFBRDADDR 0x8919
#define SIOCSIFBRDADDR 0x891a
#define SIOCGIFNETMASK 0x891b
#define SIOCSIFNETMASK 0x891c
#define SIOCGIFMETRIC 0x891d
#define SIOCGIFMTU 0x8921
#define SIOCSIFMTU 0x8922
#define SIOCGIFHWADDR 0x8927
#define SIOCGIFINDEX 0x8933

#define IFNAMSIZ 16
struct k_ifreq {                       /* struct ifreq: 40 bytes on x86_64 */
    char name[IFNAMSIZ];
    union {
        struct { uint16_t family; uint16_t port; uint32_t addr; uint8_t zero[8]; } sin;
        struct { uint16_t family; uint8_t data[14]; } sa;
        int16_t flags;
        int32_t ivalue;
        uint8_t pad[24];
    } u;
};
struct k_ifconf { int32_t len, pad; uint64_t buf; };

static int is_root(void) { return cred_is_root(cred_current()); }

static ip4_t classful_mask(ip4_t a) {
    if ((a >> 31) == 0) return 0xff000000;
    if ((a >> 30) == 2) return 0xffff0000;
    return 0xffffff00;
}

static void set_sin(struct k_ifreq *r, ip4_t a) {
    memset(&r->u, 0, sizeof r->u);
    r->u.sin.family = 2;
    r->u.sin.addr = htonl32(a);
}

static int if_conf(unsigned long arg) {
    struct k_ifconf c;
    if (copy_from_user(&c, (const void *)arg, sizeof c) < 0) return -E_FAULT;
    int need = 0, done = 0;
    for (int i = 0; netif_get(i); i++) {
        struct netif *n = netif_get(i);
        if (!n->addr) continue;
        need += (int)sizeof(struct k_ifreq);
        if (!c.buf) continue;
        if (done + (int)sizeof(struct k_ifreq) > c.len) break;
        struct k_ifreq r;
        memset(&r, 0, sizeof r);
        strlcpy(r.name, n->name, IFNAMSIZ);
        set_sin(&r, n->addr);
        if (copy_to_user((void *)(c.buf + (uint64_t)done), &r, sizeof r) < 0) return -E_FAULT;
        done += (int)sizeof r;
    }
    c.len = c.buf ? done : need;
    return copy_to_user((void *)arg, &c, sizeof c) < 0 ? -E_FAULT : 0;
}

/* struct rtentry offsets (Linux x86_64) */
#define RT_DST 8
#define RT_GW 24
#define RT_MASK 40
#define RT_FLAGS 56
#define RT_METRIC 80
#define RT_DEV 88
#define RT_SIZE 120

static int route_ioctl(unsigned long cmd, unsigned long arg) {
    uint8_t rt[RT_SIZE];
    if (copy_from_user(rt, (const void *)arg, sizeof rt) < 0) return -E_FAULT;
    uint16_t fam;
    memcpy(&fam, rt + RT_DST, 2);
    if (fam != 2) return -E_AFNOSUPPORT;
    uint32_t v;
    memcpy(&v, rt + RT_DST + 4, 4);
    ip4_t dst = ntohl32(v);
    memcpy(&v, rt + RT_GW + 4, 4);
    ip4_t gw = ntohl32(v);
    memcpy(&v, rt + RT_MASK + 4, 4);
    ip4_t mask = ntohl32(v);
    uint16_t flags;
    memcpy(&flags, rt + RT_FLAGS, 2);
    int16_t metric;
    memcpy(&metric, rt + RT_METRIC, 2);
    uint64_t devp;
    memcpy(&devp, rt + RT_DEV, 8);
    if (flags & RTF_HOST) mask = 0xffffffff;
    if (!(flags & RTF_GATEWAY)) gw = 0;
    /* the mask must be contiguous ones */
    if (mask && ((~mask + 1) & ~mask)) return -E_INVAL;
    if (dst & ~mask) return -E_INVAL;
    struct netif *nif = NULL;
    if (devp) {
        char name[IFNAMSIZ];
        long n = strncpy_from_user(name, (const char *)devp, sizeof name);
        if (n < 0) return n == -36 ? -19 : (int)n;
        nif = netif_by_name(name);
        if (!nif) return -19;                           /* ENODEV */
    }
    if (cmd == SIOCDELRT)
        return route_del(dst, mask, (flags & RTF_GATEWAY) ? gw : 0xffffffff, nif) < 0 ? -3 : 0;
    if (!nif) {
        /* The interface through which the gateway (or the destination) is reachable. */
        ip4_t nh, src;
        if (route_lookup(gw ? gw : dst, &nif, &nh, &src) < 0 || nif->is_loopback) return -E_NETUNREACH;
        if (gw && nh != gw) return -E_NETUNREACH;      /* the gateway must be on a link */
    }
    return route_add(dst, mask, gw, nif, flags, metric > 0 ? metric - 1 : 0);
}

int net_ioctl(unsigned long cmd, unsigned long arg) {
    switch (cmd) {
    case SIOCGIFCONF: return if_conf(arg);
    case SIOCADDRT: case SIOCDELRT:
        if (!is_root()) return -E_PERM;
        return route_ioctl(cmd, arg);
    case SIOCGIFNAME: case SIOCGIFFLAGS: case SIOCSIFFLAGS: case SIOCGIFADDR: case SIOCSIFADDR:
    case SIOCGIFDSTADDR: case SIOCGIFBRDADDR: case SIOCSIFBRDADDR: case SIOCGIFNETMASK:
    case SIOCSIFNETMASK: case SIOCGIFMETRIC: case SIOCGIFMTU: case SIOCSIFMTU:
    case SIOCGIFHWADDR: case SIOCGIFINDEX:
        break;
    default:
        return -25;                                     /* ENOTTY */
    }
    struct k_ifreq r;
    if (copy_from_user(&r, (const void *)arg, sizeof r) < 0) return -E_FAULT;
    r.name[IFNAMSIZ - 1] = 0;
    struct netif *n = cmd == SIOCGIFNAME ? netif_by_index(r.u.ivalue) : netif_by_name(r.name);
    if (!n) return -19;                                 /* ENODEV */
    int is_set = cmd == SIOCSIFFLAGS || cmd == SIOCSIFADDR || cmd == SIOCSIFBRDADDR ||
                 cmd == SIOCSIFNETMASK || cmd == SIOCSIFMTU;
    if (is_set && !is_root()) return -E_PERM;
    ip4_t a = ntohl32(r.u.sin.addr);
    switch (cmd) {
    case SIOCGIFNAME: strlcpy(r.name, n->name, IFNAMSIZ); break;
    case SIOCGIFINDEX: r.u.ivalue = n->index; break;
    case SIOCGIFFLAGS: r.u.flags = (int16_t)(n->flags & 0xffff); break;
    case SIOCSIFFLAGS: netif_set_flags(n, (uint16_t)r.u.flags); break;
    case SIOCGIFADDR:
        if (!n->addr) return -E_ADDRNOTAVAIL;
        set_sin(&r, n->addr);
        break;
    case SIOCSIFADDR: {
        if (r.u.sin.family != 2) return -E_INVAL;
        if (a == IP4_BROADCAST || ip4_is_multicast(a)) return -E_INVAL;
        ip4_t mask = n->netmask && n->addr ? n->netmask : classful_mask(a);
        if (n->is_loopback) mask = 0xff000000;
        if (a == 0) {
            route_del_netif(n);
            n->addr = n->netmask = n->broadcast = 0;
            arp_flush_netif(n);
        } else {
            netif_set_addr(n, a, mask);
        }
        char b[16];
        kprintf("net: %s: address %s\n", n->name, ip4_str(a, b));
        break;
    }
    case SIOCGIFNETMASK:
        if (!n->addr) return -E_ADDRNOTAVAIL;
        set_sin(&r, n->netmask);
        break;
    case SIOCSIFNETMASK:
        if (a && ((~a + 1) & ~a)) return -E_INVAL;        /* not contiguous */
        if (n->addr) netif_set_addr(n, n->addr, a);
        else n->netmask = a;
        break;
    case SIOCGIFBRDADDR:
        if (!n->addr) return -E_ADDRNOTAVAIL;
        set_sin(&r, n->broadcast);
        break;
    case SIOCSIFBRDADDR: n->broadcast = a; break;
    case SIOCGIFDSTADDR: return -E_ADDRNOTAVAIL;
    case SIOCGIFMETRIC: r.u.ivalue = 0; break;
    case SIOCGIFMTU: r.u.ivalue = (int32_t)n->mtu; break;
    case SIOCSIFMTU:
        /* Ethernet: 68..1500 (receive buffers are 2 KiB; no jumbo frames). */
        if (r.u.ivalue < 68 || r.u.ivalue > (n->is_loopback ? 16384 : 1500)) return -E_INVAL;
        n->mtu = (uint32_t)r.u.ivalue;
        break;
    case SIOCGIFHWADDR:
        memset(&r.u, 0, sizeof r.u);
        r.u.sa.family = n->is_loopback ? 772 : 1;       /* ARPHRD_LOOPBACK / ARPHRD_ETHER */
        memcpy(r.u.sa.data, n->mac, 6);
        break;
    }
    if (!is_set && copy_to_user((void *)arg, &r, sizeof r) < 0) return -E_FAULT;
    return 0;
}

/* ---- k36_netinfo ------------------------------------------------------------------------ */

struct text { char *buf; size_t len, cap; int oom; };

static void tline(void *ctx, const char *fmt, ...) {
    struct text *t = ctx;
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    int n = kvsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (n < 0 || t->oom) return;
    if ((size_t)n >= sizeof line) n = sizeof line - 1;
    if (t->len + (size_t)n + 1 > t->cap) {
        size_t nc = t->cap ? t->cap * 2 : 4096;
        while (nc < t->len + (size_t)n + 1) nc *= 2;
        char *nb = kmalloc(nc);
        if (!nb) { t->oom = 1; return; }
        if (t->buf) { memcpy(nb, t->buf, t->len); kfree(t->buf); }
        t->buf = nb;
        t->cap = nc;
    }
    memcpy(t->buf + t->len, line, (size_t)n);
    t->len += (size_t)n;
    t->buf[t->len] = 0;
}

static void info_ifaces(struct text *t) {
    tline(t, "# NAME INDEX FLAGS MTU MAC ADDR NETMASK BROADCAST RX_PKTS RX_BYTES RX_ERR RX_DROP "
             "TX_PKTS TX_BYTES TX_ERR TX_DROP IRQMODE DRIVER\n");
    char a[16], m[16], b[16];
    for (int i = 0; netif_get(i); i++) {
        struct netif *n = netif_get(i);
        const uint8_t *h = n->mac;
        tline(t, "%s %d %x %u %02x:%02x:%02x:%02x:%02x:%02x %s %s %s %lu %lu %lu %lu %lu %lu %lu %lu %s %s\n",
              n->name, n->index, n->flags, n->mtu, h[0], h[1], h[2], h[3], h[4], h[5],
              n->addr ? ip4_str(n->addr, a) : "-", n->addr ? ip4_str(n->netmask, m) : "-",
              n->addr && !n->is_loopback ? ip4_str(n->broadcast, b) : "-",
              n->st.rx_packets, n->st.rx_bytes, n->st.rx_errors, n->st.rx_dropped,
              n->st.tx_packets, n->st.tx_bytes, n->st.tx_errors, n->st.tx_dropped,
              n->irq_mode ? n->irq_mode : "-", n->driver ? n->driver : "-");
    }
}

static void info_routes(struct text *t) {
    tline(t, "# DEST NETMASK GATEWAY FLAGS IFACE METRIC\n");
    char d[16], m[16], g[16];
    const struct route *r;
    for (int i = 0; (r = route_get(i)); i++) {
        char fl[4];
        int k = 0;
        if (r->flags & RTF_UP) fl[k++] = 'U';
        if (r->flags & RTF_GATEWAY) fl[k++] = 'G';
        if (r->flags & RTF_HOST) fl[k++] = 'H';
        fl[k] = 0;
        tline(t, "%s %s %s %s %s %d\n", ip4_str(r->dst, d), ip4_str(r->mask, m),
              ip4_str(r->gw, g), fl, r->nif->name, r->metric);
    }
}

static void info_sockets(struct text *t) {
    tline(t, "# PROTO LOCAL REMOTE STATE RECVQ SENDQ OWNER_PID\n");
    tcp_dump(tline, t);
    char a[16], b[16];
    for (struct sock *s = sock_first(); s; s = s->next) {
        if (s->type == SOCK_STREAM) continue;
        tline(t, "%s %s:%u %s:%u %s %u 0 %d\n", s->type == SOCK_DGRAM ? "udp" : "raw",
              ip4_str(s->laddr, a), s->lport, ip4_str(s->raddr, b), s->rport,
              s->connected ? "CONNECTED" : s->bound ? "BOUND" : "-", s->rxq.bytes, sock_owner_pid(s));
    }
}

static void info_stats(struct text *t) {
    struct net_counters *c = &net_ctr;
    tline(t, "sockets %d\ntcbs %d\ntcp_timewait %d\ntcp_orphans %d\npkts_live %d\npkt_bytes_live %u\n"
             "sockbuf_bytes %u\narp_entries %d\nip_reasm_pending %d\n",
          sock_count(), tcp_tcb_count(), tcp_timewait_count(), tcp_orphan_count(), net_pkt_live(),
          net_pkt_bytes_live(), sockbuf_used(), arp_count(), ip_reasm_count());
#define C(x) tline(t, #x " %lu\n", c->x)
    C(ip_in); C(ip_out); C(ip_bad); C(ip_not_for_us); C(ip_frag_in); C(ip_reasm_ok);
    C(ip_reasm_fail); C(ip_reasm_timeout); C(ip_noroute); C(ip_toobig);
    C(icmp_in); C(icmp_out); C(icmp_bad); C(icmp_ratelimited);
    C(udp_in); C(udp_out); C(udp_noport); C(udp_bad); C(udp_rcvbuf_drop);
    C(tcp_in); C(tcp_out); C(tcp_bad); C(tcp_rexmt); C(tcp_fast_rexmt); C(tcp_timeouts);
    C(tcp_rst_in); C(tcp_rst_out); C(tcp_active); C(tcp_passive); C(tcp_synq_drop); C(tcp_ooo);
    C(tcp_dup); C(tcp_challenge_ack); C(tcp_probes);
    C(arp_in); C(arp_out); C(arp_fail); C(arp_queue_drop); C(pkt_alloc_fail);
#undef C
}

long sys_k36_netinfo(long what, long ubuf, long cap, long a3, long a4, long a5) {
    (void)a3; (void)a4; (void)a5;
    struct text t = { 0, 0, 0, 0 };
    switch (what) {
    case K36_NET_IFACES: info_ifaces(&t); break;
    case K36_NET_ROUTES: info_routes(&t); break;
    case K36_NET_SOCKETS: info_sockets(&t); break;
    case K36_NET_STATS: info_stats(&t); break;
    case K36_NET_ARP:
        tline(&t, "# IP MAC STATE IFACE EXPIRES_MS\n");
        arp_dump(tline, &t);
        break;
    default: return -E_INVAL;
    }
    if (t.oom) { kfree(t.buf); return -E_NOMEM; }
    long r = (long)t.len;
    if (cap < 0) r = -E_INVAL;
    else if (cap > 0 && ubuf) {
        size_t n = t.len + 1 <= (size_t)cap ? t.len + 1 : (size_t)cap;
        if (t.buf && copy_to_user((void *)ubuf, t.buf, n) < 0) r = -E_FAULT;
        else if (!t.buf && copy_to_user((void *)ubuf, "", 1) < 0) r = -E_FAULT;
    }
    kfree(t.buf);
    return r;
}
