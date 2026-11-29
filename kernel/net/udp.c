/* UDP (RFC 768, RFC 1122 4.1) and raw IP sockets: demultiplexing to sockets, checksums,
 * the datagram receive queues, output, ICMP error delivery. The socket system calls that
 * drive this are in socket.c. */
#include <kernel/net.h>
#include <kernel/string.h>

#define SOCK_STREAM 1
#define SOCK_DGRAM 2
#define SOCK_RAW 3

/* Queue a datagram on a socket, within its receive buffer and the global budget. */
static int sock_enqueue(struct sock *sk, struct pkt *p) {
    if (sk->shut_rd || sk->rxq.bytes + p->len > sk->rcvbuf || sockbuf_charge(p->size) < 0) {
        net_ctr.udp_rcvbuf_drop++;
        return -1;
    }
    p->stamp_ms = net_now_ms();
    pktq_push(&sk->rxq, p);
    sock_wake(sk);
    return 0;
}

/* Does socket sk accept a datagram for dst:dport from src:sport? 2 = exact (connected or
 * bound to dst), 1 = wildcard, 0 = no. */
static int udp_match(struct sock *sk, ip4_t src, uint16_t sport, ip4_t dst, uint16_t dport) {
    if (sk->type != SOCK_DGRAM || !sk->bound || sk->lport != dport) return 0;
    if (sk->laddr && sk->laddr != dst) return 0;     /* bound to one address: only that one */
    if (sk->connected && (sk->raddr != src || sk->rport != sport)) return 0;
    return (sk->connected || sk->laddr) ? 2 : 1;
}

void udp_input(struct netif *nif, struct pkt *p, ip4_t src, ip4_t dst, const uint8_t *iph,
               uint32_t iplen) {
    (void)nif;
    net_ctr.udp_in++;
    if (p->len < 8) goto bad;
    uint8_t *u = p->data;
    uint32_t ulen = get16(u + 4);
    if (ulen < 8 || ulen > p->len) goto bad;
    pkt_trim(p, ulen);
    uint16_t csum;
    memcpy(&csum, u + 6, 2);
    if (csum) {   /* 0 = sender did not compute one (allowed for UDP over IPv4) */
        uint32_t s = csum_partial(u, ulen, csum_pseudo(src, dst, IPPROTO_UDP, ulen));
        if (csum_fold(s) != 0) goto bad;
    }
    uint16_t sport = get16(u), dport = get16(u + 2);
    int bcast = dst == IP4_BROADCAST || ip_is_broadcast(dst);
    struct sock *best = NULL;
    int best_score = 0, delivered = 0;
    for (struct sock *sk = sock_first(); sk; sk = sk->next) {
        int m = udp_match(sk, src, sport, dst, dport);
        if (!m) continue;
        if (bcast) {
            /* Broadcasts go to every listening socket (several DHCP clients, ...). */
            struct pkt *c = pkt_clone(p);
            if (!c) break;
            pkt_pull(c, 8);
            c->src = src; c->sport = sport; c->dst = dst; c->dport = dport;
            if (sock_enqueue(sk, c) < 0) pkt_free(c);
            delivered = 1;
        } else if (m > best_score) {
            best = sk;
            best_score = m;
        }
    }
    if (bcast) { if (!delivered) net_ctr.udp_noport++; pkt_free(p); return; }
    if (!best) {
        net_ctr.udp_noport++;
        icmp_send_error(iph, iplen, 3, 3);       /* port unreachable */
        pkt_free(p);
        return;
    }
    pkt_pull(p, 8);
    p->src = src; p->sport = sport; p->dst = dst; p->dport = dport;
    if (sock_enqueue(best, p) < 0) pkt_free(p);
    return;
bad:
    net_ctr.udp_bad++;
    pkt_free(p);
}

void udp_error(ip4_t src, uint16_t sport, ip4_t dst, uint16_t dport, int err) {
    (void)src;
    /* Only connected sockets hear about errors (Linux without IP_RECVERR): an unconnected
     * socket cannot tell which of its destinations failed. */
    for (struct sock *sk = sock_first(); sk; sk = sk->next) {
        if (sk->type != SOCK_DGRAM || !sk->connected || sk->lport != sport) continue;
        if (sk->raddr != dst || sk->rport != dport) continue;
        sk->error = err;
        sock_wake(sk);
    }
}

void raw_input(struct pkt *p, uint8_t proto, ip4_t src, ip4_t dst) {
    struct sock *last = NULL;
    for (struct sock *sk = sock_first(); sk; sk = sk->next) {
        if (sk->type != SOCK_RAW || sk->protocol != proto) continue;
        if (sk->laddr && sk->laddr != dst) continue;
        if (sk->connected && sk->raddr != src) continue;
        if (last) {
            struct pkt *c = pkt_clone(p);
            if (c && sock_enqueue(last, c) < 0) pkt_free(c);
        }
        last = sk;
    }
    p->src = src;
    p->dst = dst;
    p->sport = p->dport = 0;
    if (!last || sock_enqueue(last, p) < 0) pkt_free(p);
}

/* p->data = UDP payload. Consumes p. */
int udp_output(struct sock *sk, struct pkt *p, ip4_t dst, uint16_t dport) {
    uint32_t ulen = p->len + 8;
    if (ulen > 65535) { pkt_free(p); return -90; }
    ip4_t src = sk->laddr;
    if (!src) {
        struct netif *nif;
        ip4_t nh;
        int r = route_lookup(dst, &nif, &nh, &src);
        if (r < 0) { pkt_free(p); return r; }
    }
    uint8_t *u = pkt_push(p, 8);
    if (!u) { pkt_free(p); return -105; }
    put16(u, sk->lport);
    put16(u + 2, dport);
    put16(u + 4, (uint16_t)ulen);
    u[6] = u[7] = 0;
    uint16_t c = csum_fold(csum_partial(u, ulen, csum_pseudo(src, dst, IPPROTO_UDP, ulen)));
    if (c == 0) c = 0xffff;                  /* 0 would mean "no checksum" */
    memcpy(u + 6, &c, 2);
    net_ctr.udp_out++;
    struct ip_opts o = { sk->ttl, sk->tos, 0, sk->dontroute, sk->broadcast };
    return ip_output(p, src, dst, IPPROTO_UDP, &o);
}

/* p->data = the protocol header + payload (e.g. an ICMP message). Consumes p. */
int raw_output(struct sock *sk, struct pkt *p, ip4_t dst) {
    struct ip_opts o = { sk->ttl, sk->tos, 0, sk->dontroute, sk->broadcast };
    return ip_output(p, sk->laddr, dst, (uint8_t)sk->protocol, &o);
}
