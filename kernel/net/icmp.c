/* ICMP (RFC 792, RFC 1122 3.2.2): echo replies, error generation (destination unreachable,
 * time exceeded) with the RFC 1122 restrictions and a rate limit, and delivery of received
 * errors to the transport protocols and to raw sockets. */
#include <kernel/net.h>
#include <kernel/string.h>

#define ICMP_ECHOREPLY 0
#define ICMP_UNREACH 3
#define ICMP_ECHO 8
#define ICMP_TIMXCEED 11
#define ICMP_PARAMPROB 12

/* Token bucket for error messages: at most ICMP_RATE per second, bursts of ICMP_BURST
 * (Linux: icmp_ratelimit 1/s per destination; a global limit is enough here and keeps a
 * flood of bad packets from turning us into an amplifier). */
#define ICMP_RATE 100
#define ICMP_BURST 50
static uint64_t tokens = ICMP_BURST, last_fill;

static int ratelimit_ok(void) {
    uint64_t now = net_now_ms();
    uint64_t add = (now - last_fill) * ICMP_RATE / 1000;
    if (add) {
        tokens = tokens + add > ICMP_BURST ? ICMP_BURST : tokens + add;
        last_fill = now;
    }
    if (!tokens) { net_ctr.icmp_ratelimited++; return 0; }
    tokens--;
    return 1;
}

static void icmp_send(ip4_t src, ip4_t dst, uint8_t type, uint8_t code, uint32_t rest,
                      const uint8_t *data, uint32_t len) {
    struct pkt *p = pkt_alloc(8 + len);
    if (!p) return;
    uint8_t *m = pkt_put(p, 8 + len);
    m[0] = type;
    m[1] = code;
    m[2] = m[3] = 0;
    put32(m + 4, rest);
    memcpy(m + 8, data, len);
    uint16_t c = csum_fold(csum_partial(m, 8 + len, 0));
    memcpy(m + 2, &c, 2);
    net_ctr.icmp_out++;
    ip_output(p, src, dst, IPPROTO_ICMP, NULL);
}

void icmp_send_error(const uint8_t *iph, uint32_t len, uint8_t type, uint8_t code) {
    if (len < IP_HLEN) return;
    uint32_t hl = (uint32_t)(iph[0] & 15) * 4;
    if (hl < IP_HLEN || hl > len) return;
    ip4_t src = get32(iph + 12), dst = get32(iph + 16);
    /* RFC 1122 3.2.2: never about an ICMP error, a non-first fragment, a broadcast or
     * multicast datagram, or one whose source is not a unicast host. */
    if (get16(iph + 6) & 0x1fff) return;
    if (dst == IP4_BROADCAST || ip_is_broadcast(dst) || ip4_is_multicast(dst)) return;
    if (src == 0 || src == IP4_BROADCAST || ip_is_broadcast(src) || ip4_is_multicast(src)) return;
    if (iph[9] == IPPROTO_ICMP) {
        if (len < hl + 1) return;
        uint8_t t = iph[hl];
        if (t != ICMP_ECHO && t != ICMP_ECHOREPLY && t != 13 && t != 14) return;   /* an error */
    }
    if (!ratelimit_ok()) return;
    /* Quote the IP header and the first 8 data bytes (RFC 792); Linux quotes more, which
     * is allowed (RFC 1812) - 8 is what every receiver needs for the port numbers. */
    uint32_t q = hl + 8 < len ? hl + 8 : len;
    icmp_send(ip_is_local(dst) ? dst : 0, src, type, code, 0, iph, q);
}

static int unreach_errno(uint8_t code) {
    switch (code) {
    case 0: case 6: case 9: case 11: return 101;     /* ENETUNREACH */
    case 2: return 92;                                /* ENOPROTOOPT (as Linux) */
    case 3: return 111;                               /* ECONNREFUSED */
    case 4: return 90;                                /* EMSGSIZE: fragmentation needed */
    case 5: return 95;                                /* source route failed: EOPNOTSUPP */
    case 13: return 113;                              /* administratively prohibited */
    default: return 113;                              /* EHOSTUNREACH */
    }
}

void net_report_error(const uint8_t *iph, uint32_t len, int err, int hard) {
    if (len < IP_HLEN) return;
    uint32_t hl = (uint32_t)(iph[0] & 15) * 4;
    if (hl < IP_HLEN || len < hl + 8 || (iph[0] >> 4) != 4) return;
    ip4_t src = get32(iph + 12), dst = get32(iph + 16);
    const uint8_t *th = iph + hl;
    uint16_t sport = get16(th), dport = get16(th + 2);
    if (iph[9] == IPPROTO_UDP) udp_error(src, sport, dst, dport, err);
    else if (iph[9] == IPPROTO_TCP) tcp_error(src, sport, dst, dport, err, hard);
}

void icmp_input(struct netif *nif, struct pkt *p, ip4_t src, ip4_t dst, const uint8_t *iph) {
    (void)nif;
    net_ctr.icmp_in++;
    if (p->len < 8 || csum_fold(csum_partial(p->data, p->len, 0)) != 0) {
        net_ctr.icmp_bad++;
        pkt_free(p);
        return;
    }
    uint8_t type = p->data[0], code = p->data[1];
    /* Raw sockets see every ICMP message, with its IP header (Linux semantics). */
    uint32_t hl = (uint32_t)(iph[0] & 15) * 4;
    struct pkt *copy = pkt_copy(iph, hl + p->len);
    if (copy) { raw_input(copy, IPPROTO_ICMP, src, dst); }

    if (type == ICMP_ECHO) {
        /* Reply to unicast echo only (Linux icmp_echo_ignore_broadcasts = 1). */
        if (dst != IP4_BROADCAST && !ip_is_broadcast(dst)) {
            icmp_send(dst, src, ICMP_ECHOREPLY, 0, get32(p->data + 4), p->data + 8, p->len - 8);
        }
    } else if (type == ICMP_UNREACH || type == ICMP_TIMXCEED || type == ICMP_PARAMPROB) {
        int err = type == ICMP_UNREACH ? unreach_errno(code) : 113;
        /* Hard errors (RFC 1122 4.2.3.9): protocol and port unreachable abort a connection
         * attempt; the others are "soft" and only reported if the connection then fails. */
        int hard = type == ICMP_UNREACH && (code == 2 || code == 3);
        net_report_error(p->data + 8, p->len - 8, err, hard);
    }
    pkt_free(p);
}
