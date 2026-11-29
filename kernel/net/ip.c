/* IPv4 (RFC 791, RFC 1122 section 3): input checks, delivery to ICMP/UDP/TCP, output with
 * routing, reassembly of received fragments, the routing table.
 *
 * kern36 is a host, not a router: packets for other hosts are dropped, never forwarded, and
 * TTL is only set on output. Fragmentation on SEND is not implemented (datagrams larger than
 * the MTU fail with EMSGSIZE; TCP never produces them); received fragments ARE reassembled,
 * with bounded memory (IP_REASM_MAX datagrams, IP_REASM_BYTES_MAX bytes) and a 30 s timeout
 * after which an ICMP "fragment reassembly time exceeded" is sent (RFC 792), if the first
 * fragment had arrived. IP options are accepted and ignored. No IPv6 at all. */
#include <kernel/net.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/string.h>

/* ---- routing table ------------------------------------------------------------------- */

static struct route routes[ROUTE_MAX];

const struct route *route_get(int i) {
    for (int k = 0; k < ROUTE_MAX; k++)
        if (routes[k].used && i-- == 0) return &routes[k];
    return NULL;
}

int route_add(ip4_t dst, ip4_t mask, ip4_t gw, struct netif *nif, int flags, int metric) {
    dst &= mask;
    for (int i = 0; i < ROUTE_MAX; i++)
        if (routes[i].used && routes[i].dst == dst && routes[i].mask == mask &&
            routes[i].gw == gw && routes[i].metric == metric) return -17;   /* EEXIST */
    for (int i = 0; i < ROUTE_MAX; i++) {
        if (routes[i].used) continue;
        routes[i] = (struct route){ dst, mask, gw, nif, (uint16_t)(flags | RTF_UP | (gw ? RTF_GATEWAY : 0)),
                                    (int16_t)metric, 1 };
        if (mask == 0xffffffff) routes[i].flags |= RTF_HOST;
        return 0;
    }
    return -105;                                                            /* ENOBUFS */
}

/* nif == NULL / gw == 0xffffffff: any. */
int route_del(ip4_t dst, ip4_t mask, ip4_t gw, struct netif *nif) {
    for (int i = 0; i < ROUTE_MAX; i++) {
        struct route *r = &routes[i];
        if (!r->used || r->dst != (dst & mask) || r->mask != mask) continue;
        if (nif && r->nif != nif) continue;
        if (gw != 0xffffffff && r->gw != gw) continue;
        r->used = 0;
        return 0;
    }
    return -3;                                                              /* ESRCH */
}

void route_del_netif(struct netif *nif) {
    for (int i = 0; i < ROUTE_MAX; i++)
        if (routes[i].used && routes[i].nif == nif) routes[i].used = 0;
}

int ip_is_local(ip4_t a) {
    if (ip4_is_loopback(a)) return 1;
    for (int i = 0; netif_get(i); i++) {
        struct netif *n = netif_get(i);
        if (n->addr && n->addr == a && (n->flags & IFF_UP)) return 1;
    }
    return 0;
}

int ip_is_broadcast(ip4_t a) {
    if (a == IP4_BROADCAST) return 1;
    for (int i = 0; netif_get(i); i++) {
        struct netif *n = netif_get(i);
        if (n->broadcast && n->broadcast == a && n->netmask != 0xffffffff) return 1;
    }
    return 0;
}

int route_lookup(ip4_t dst, struct netif **nifp, ip4_t *nh, ip4_t *src) {
    /* Our own addresses go over lo, whichever interface they belong to (as on Linux). */
    if (ip_is_local(dst)) {
        struct netif *lo = netif_loopback();
        *nifp = lo;
        *nh = dst;
        *src = ip4_is_loopback(dst) ? IP4(127, 0, 0, 1) : dst;
        return 0;
    }
    /* Limited broadcast (DHCP before we have an address): the first Ethernet interface that
     * is up. kern36 has no SO_BINDTODEVICE; one card is the normal case. */
    if (dst == IP4_BROADCAST) {
        for (int i = 0; netif_get(i); i++) {
            struct netif *n = netif_get(i);
            if (!n->is_loopback && (n->flags & IFF_UP)) {
                *nifp = n;
                *nh = dst;
                *src = n->addr;
                return 0;
            }
        }
        return -101;
    }
    struct route *best = NULL;
    for (int i = 0; i < ROUTE_MAX; i++) {
        struct route *r = &routes[i];
        if (!r->used || !(r->nif->flags & IFF_UP) || (dst & r->mask) != r->dst) continue;
        /* longest prefix wins; on a tie the lower metric */
        if (!best || r->mask > best->mask || (r->mask == best->mask && r->metric < best->metric))
            best = r;
    }
    if (!best) return -101;                                                 /* ENETUNREACH */
    *nifp = best->nif;
    *nh = best->gw ? best->gw : dst;
    *src = best->nif->addr;
    return 0;
}

/* ---- output -------------------------------------------------------------------------- */

static uint16_t ip_id;

int ip_output(struct pkt *p, ip4_t src, ip4_t dst, uint8_t proto, const struct ip_opts *o) {
    struct netif *nif;
    ip4_t nh, rsrc;
    int r = route_lookup(dst, &nif, &nh, &rsrc);
    if (r < 0) { net_ctr.ip_noroute++; pkt_free(p); return r; }
    if (o && o->dontroute && nh != dst) { pkt_free(p); return -101; }
    if (!src) src = rsrc;
    if (p->len + IP_HLEN > nif->mtu) { net_ctr.ip_toobig++; pkt_free(p); return -90; }  /* EMSGSIZE */
    uint8_t *h = pkt_push(p, IP_HLEN);
    if (!h) { pkt_free(p); return -105; }
    if (!ip_id) ip_id = (uint16_t)net_random();
    h[0] = 0x45;
    h[1] = o ? o->tos : 0;
    put16(h + 2, (uint16_t)p->len);
    put16(h + 4, ip_id++);
    put16(h + 6, (o && o->df) ? 0x4000 : 0);
    h[8] = o && o->ttl ? o->ttl : IP_DEFAULT_TTL;
    h[9] = proto;
    h[10] = h[11] = 0;
    put32(h + 12, src);
    put32(h + 16, dst);
    uint16_t c = csum_fold(csum_partial(h, IP_HLEN, 0));
    memcpy(h + 10, &c, 2);
    net_ctr.ip_out++;
    if (nif->is_loopback) return nif->ops->xmit(nif, p);
    return ether_output_ip(nif, nh, p);
}

/* ---- reassembly (RFC 815 style, with a bitmap of 8-byte blocks) ---------------------------- */

#define IP_REASM_MAX 16
#define IP_REASM_BYTES_MAX (512u << 10)
#define IP_REASM_TIMEOUT_MS 30000
#define IP_MAXPACKET 65535

struct reasm {
    int used;
    ip4_t src, dst;
    uint16_t id;
    uint8_t proto;
    uint64_t deadline;
    uint8_t *data;               /* payload bytes [0, cap) */
    uint32_t cap;
    uint32_t total;              /* payload length once the last fragment is seen, else 0 */
    uint8_t *have;               /* bitmap, one bit per 8-byte block (8192 bits max) */
    uint8_t hdr[60];             /* IP header of the first fragment (for ICMP errors) */
    uint32_t hdrlen;             /* 0 until the offset-0 fragment arrived */
    struct netif *nif;
};
static struct reasm rq[IP_REASM_MAX];
static uint32_t reasm_bytes;

int ip_reasm_count(void) {
    int n = 0;
    for (int i = 0; i < IP_REASM_MAX; i++) n += rq[i].used;
    return n;
}

static void reasm_free(struct reasm *r) {
    reasm_bytes -= r->cap;
    kfree(r->data);
    kfree(r->have);
    memset(r, 0, sizeof *r);
}

static int reasm_grow(struct reasm *r, uint32_t need) {
    if (need <= r->cap) return 0;
    uint32_t nc = r->cap ? r->cap : 2048;
    while (nc < need) nc *= 2;
    if (nc > IP_MAXPACKET) nc = IP_MAXPACKET;
    if (reasm_bytes - r->cap + nc > IP_REASM_BYTES_MAX) return -1;
    uint8_t *nd = kmalloc(nc);
    if (!nd) return -1;
    if (r->data) { memcpy(nd, r->data, r->cap); kfree(r->data); }
    reasm_bytes += nc - r->cap;
    r->data = nd;
    r->cap = nc;
    return 0;
}

/* Offer one fragment; returns a complete datagram (IP header + payload) or NULL. */
static struct pkt *reasm_add(struct netif *nif, const uint8_t *iph, uint32_t hl,
                             const uint8_t *pl, uint32_t plen, uint32_t off, int more) {
    ip4_t src = get32(iph + 12), dst = get32(iph + 16);
    uint16_t id = get16(iph + 4);
    uint8_t proto = iph[9];
    uint32_t end = off + plen;
    net_ctr.ip_frag_in++;
    /* Every fragment but the last carries a multiple of 8 bytes (RFC 791); the datagram
     * cannot exceed 65535 bytes with its header. */
    if ((more && (plen & 7)) || end + hl > IP_MAXPACKET || (plen == 0 && more)) {
        net_ctr.ip_reasm_fail++;
        return NULL;
    }
    struct reasm *r = NULL, *free_slot = NULL;
    for (int i = 0; i < IP_REASM_MAX; i++) {
        if (rq[i].used && rq[i].src == src && rq[i].dst == dst && rq[i].id == id && rq[i].proto == proto) { r = &rq[i]; break; }
        if (!rq[i].used && !free_slot) free_slot = &rq[i];
    }
    if (!r) {
        if (!free_slot) { net_ctr.ip_reasm_fail++; return NULL; }   /* table full: drop */
        r = free_slot;
        memset(r, 0, sizeof *r);
        r->have = kzalloc(IP_MAXPACKET / 8 / 8 + 1);
        if (!r->have) { net_ctr.ip_reasm_fail++; return NULL; }
        r->used = 1;
        r->src = src; r->dst = dst; r->id = id; r->proto = proto;
        r->deadline = net_now_ms() + IP_REASM_TIMEOUT_MS;
        r->nif = nif;
    }
    if (!more) {
        if (r->total && r->total != end) goto bad;   /* two different "last" fragments */
        r->total = end;
    }
    if (r->total && end > r->total) goto bad;
    if (reasm_grow(r, end) < 0) goto bad;
    /* Overlaps: the newest copy wins (RFC 791 allows either); a hostile overlap can only
     * produce a datagram that fails its transport checksum. */
    memcpy(r->data + off, pl, plen);
    for (uint32_t b = off / 8; b < (end + 7) / 8; b++) r->have[b / 8] |= (uint8_t)(1u << (b % 8));
    if (off == 0) {
        memcpy(r->hdr, iph, hl);
        r->hdrlen = hl;
    }
    if (!r->total || !r->hdrlen) return NULL;
    for (uint32_t b = 0; b < (r->total + 7) / 8; b++)
        if (!(r->have[b / 8] & (1u << (b % 8)))) return NULL;
    /* Complete: build header (first fragment's, without fragment fields) + payload. */
    struct pkt *p = pkt_alloc(r->hdrlen + r->total);
    if (!p) goto bad;
    uint8_t *d = pkt_put(p, r->hdrlen + r->total);
    memcpy(d, r->hdr, r->hdrlen);
    memcpy(d + r->hdrlen, r->data, r->total);
    put16(d + 2, (uint16_t)(r->hdrlen + r->total));
    put16(d + 6, 0);
    p->dev = nif;
    net_ctr.ip_reasm_ok++;
    reasm_free(r);
    return p;
bad:
    net_ctr.ip_reasm_fail++;
    reasm_free(r);
    return NULL;
}

void ip_timer(uint64_t now) {
    for (int i = 0; i < IP_REASM_MAX; i++) {
        struct reasm *r = &rq[i];
        if (!r->used || now < r->deadline) continue;
        net_ctr.ip_reasm_timeout++;
        if (r->hdrlen) {
            /* ICMP time exceeded, code 1, quoting the first fragment (RFC 792). */
            uint8_t q[60 + 8];
            uint32_t n = r->hdrlen;
            memcpy(q, r->hdr, n);
            uint32_t extra = r->cap < 8 ? r->cap : 8;
            memcpy(q + n, r->data, extra);
            icmp_send_error(q, n + extra, 11, 1);
        }
        reasm_free(r);
    }
}

/* ---- input --------------------------------------------------------------------------- */

void ip_input(struct netif *nif, struct pkt *p) {
    net_ctr.ip_in++;
    if (p->len < IP_HLEN) goto bad;
    uint8_t *h = p->data;
    uint32_t hl = (uint32_t)(h[0] & 15) * 4;
    if ((h[0] >> 4) != 4 || hl < IP_HLEN || hl > p->len) goto bad;
    uint32_t tot = get16(h + 2);
    if (tot < hl || tot > p->len) goto bad;
    if (csum_fold(csum_partial(h, hl, 0)) != 0) goto bad;
    pkt_trim(p, tot);                       /* Ethernet pads short frames to 60 bytes */
    ip4_t src = get32(h + 12), dst = get32(h + 16);
    /* Martians: a source that is broadcast/multicast, or loopback arriving from a wire. */
    if (src == IP4_BROADCAST || ip4_is_multicast(src) || (!nif->is_loopback && ip4_is_loopback(src)))
        goto bad;
    int for_us;
    if (nif->is_loopback) for_us = 1;
    else if (dst == IP4_BROADCAST || (nif->broadcast && dst == nif->broadcast)) for_us = 1;
    else if (nif->addr == 0) for_us = 1;    /* unconfigured (DHCP in progress): accept */
    else for_us = ip_is_local(dst) && !ip4_is_loopback(dst);
    if (!for_us) { net_ctr.ip_not_for_us++; pkt_free(p); return; }

    uint16_t frag = get16(h + 6);
    if (frag & 0x8000) goto bad;            /* reserved bit */
    uint32_t off = (uint32_t)(frag & 0x1fff) * 8;
    int more = (frag & 0x2000) != 0;
    if (off || more) {
        struct pkt *whole = reasm_add(nif, h, hl, h + hl, tot - hl, off, more);
        pkt_free(p);
        if (!whole) return;
        p = whole;
        h = p->data;
        tot = p->len;
    }
    uint8_t proto = h[9];
    /* Hand the transport layer its header; it can still look back at the IP header,
     * which stays in the buffer in front of p->data. */
    const uint8_t *iph = h;
    uint32_t iplen = p->len;
    if (proto == IPPROTO_ICMP) {
        pkt_pull(p, hl);
        icmp_input(nif, p, src, dst, iph);
    } else if (proto == IPPROTO_UDP) {
        pkt_pull(p, hl);
        udp_input(nif, p, src, dst, iph, iplen);
    } else if (proto == IPPROTO_TCP) {
        pkt_pull(p, hl);
        if (dst == IP4_BROADCAST || ip_is_broadcast(dst)) { pkt_free(p); return; }
        tcp_input(nif, p, src, dst);
    } else {
        /* RFC 1122 3.2.2.1: protocol unreachable (not for broadcasts) */
        if (!ip_is_broadcast(dst) && dst != IP4_BROADCAST) icmp_send_error(h, p->len, 3, 2);
        pkt_free(p);
    }
    return;
bad:
    net_ctr.ip_bad++;
    nif->st.rx_errors++;
    pkt_free(p);
}
