/* Ethernet II framing and ARP (RFC 826) with a cache, timeouts, a per-entry queue of
 * packets waiting for resolution, request retries and gratuitous ARP.
 *
 * Cache entry life: INCOMPLETE (request sent, packets queued, retried every second, given up
 * after ARP_RETRIES with "host unreachable" reported to the senders) -> REACHABLE (valid for
 * ARP_REACHABLE_MS; refreshed whenever the neighbour talks ARP to us) -> expired/reused.
 * Gratuitous ARP (sender IP == target IP) updates an existing entry only, and one that
 * claims OUR address from another MAC is logged as an address conflict. */
#include <kernel/net.h>
#include <kernel/printk.h>
#include <kernel/string.h>

#define ARP_MAX 128
#define ARP_QUEUE_MAX 8            /* packets waiting per unresolved neighbour */
#define ARP_RETRIES 3
#define ARP_RETRY_MS 1000
#define ARP_REACHABLE_MS (120 * 1000)

enum { ARP_FREE, ARP_INCOMPLETE, ARP_REACHABLE };

struct arp_entry {
    int state;
    struct netif *nif;
    ip4_t ip;
    uint8_t mac[6];
    uint64_t expires;              /* REACHABLE: end of validity; INCOMPLETE: next retry */
    int tries;
    struct pktq queue;
};
static struct arp_entry cache[ARP_MAX];
static const uint8_t bcast_mac[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };

int arp_count(void) {
    int n = 0;
    for (int i = 0; i < ARP_MAX; i++) n += cache[i].state != ARP_FREE;
    return n;
}

/* ---- Ethernet ------------------------------------------------------------------------ */

static int ether_send(struct netif *nif, const uint8_t dst[6], uint16_t type, struct pkt *p) {
    uint8_t *h = pkt_push(p, ETH_HLEN);
    if (!h) { nif->st.tx_dropped++; pkt_free(p); return -105; }
    memcpy(h, dst, 6);
    memcpy(h + 6, nif->mac, 6);
    put16(h + 12, type);
    if (!nif->link || !(nif->flags & IFF_UP)) {   /* cable unplugged: the frame is lost */
        nif->st.tx_dropped++;
        pkt_free(p);
        return 0;
    }
    return nif->ops->xmit(nif, p);
}

void ether_input(struct netif *nif, struct pkt *p) {
    if (p->len < ETH_HLEN) { nif->st.rx_errors++; pkt_free(p); return; }
    const uint8_t *h = p->data;
    int to_us = !memcmp(h, nif->mac, 6);
    int bcast = !memcmp(h, bcast_mac, 6);
    int mcast = (h[0] & 1) && !bcast;
    if (mcast) nif->st.rx_multicast++;
    /* The card filters already; in promiscuous mode we see everybody's frames and drop the
     * ones not for us here (the stack is not a bridge). */
    if (!to_us && !bcast && !mcast) { pkt_free(p); return; }
    uint16_t type = get16(h + 12);
    pkt_pull(p, ETH_HLEN);
    if (type == ETH_P_IP) {
        if (mcast) { pkt_free(p); return; }        /* no IP multicast (no IGMP) */
        ip_input(nif, p);
    } else if (type == ETH_P_ARP) {
        extern void arp_input(struct netif *, struct pkt *);
        arp_input(nif, p);
    } else {
        pkt_free(p);                                /* IPv6, VLAN, ...: not supported */
    }
}

/* ---- ARP messages -------------------------------------------------------------------- */

#define ARP_REQUEST 1
#define ARP_REPLY 2

static void arp_send(struct netif *nif, int op, const uint8_t tha[6], ip4_t tip,
                     const uint8_t *eth_dst) {
    struct pkt *p = pkt_alloc(28);
    if (!p) return;
    uint8_t *a = pkt_put(p, 28);
    put16(a, 1);                 /* hardware type Ethernet */
    put16(a + 2, ETH_P_IP);      /* protocol IPv4 */
    a[4] = 6;
    a[5] = 4;
    put16(a + 6, (uint16_t)op);
    memcpy(a + 8, nif->mac, 6);
    put32(a + 14, nif->addr);
    memcpy(a + 18, tha, 6);
    put32(a + 24, tip);
    net_ctr.arp_out++;
    ether_send(nif, eth_dst, ETH_P_ARP, p);
}

static struct arp_entry *arp_find(struct netif *nif, ip4_t ip) {
    for (int i = 0; i < ARP_MAX; i++)
        if (cache[i].state != ARP_FREE && cache[i].nif == nif && cache[i].ip == ip) return &cache[i];
    return NULL;
}

static void arp_release(struct arp_entry *e) {
    pktq_purge(&e->queue);
    memset(e, 0, sizeof *e);
}

/* A free entry, else the REACHABLE one that expires first (never an INCOMPLETE one with
 * packets waiting unless there is nothing else). */
static struct arp_entry *arp_new(struct netif *nif, ip4_t ip) {
    struct arp_entry *victim = NULL;
    for (int i = 0; i < ARP_MAX; i++) {
        struct arp_entry *e = &cache[i];
        if (e->state == ARP_FREE) { victim = e; break; }
        if (!victim || (e->state == ARP_REACHABLE &&
                        (victim->state != ARP_REACHABLE || e->expires < victim->expires)))
            victim = e;
    }
    arp_release(victim);
    victim->nif = nif;
    victim->ip = ip;
    return victim;
}

static void arp_flush_queue(struct arp_entry *e) {
    struct pkt *q;
    while ((q = pktq_pop(&e->queue))) ether_send(e->nif, e->mac, ETH_P_IP, q);
}

void arp_input(struct netif *nif, struct pkt *p) {
    net_ctr.arp_in++;
    if (p->len < 28) { pkt_free(p); return; }
    const uint8_t *a = p->data;
    if (get16(a) != 1 || get16(a + 2) != ETH_P_IP || a[4] != 6 || a[5] != 4) { pkt_free(p); return; }
    int op = get16(a + 6);
    const uint8_t *sha = a + 8;
    ip4_t spa = get32(a + 14), tpa = get32(a + 24);
    if (sha[0] & 1) { pkt_free(p); return; }             /* multicast sender MAC: bogus */
    if (spa == nif->addr && nif->addr && memcmp(sha, nif->mac, 6)) {
        char b[16];
        kprintf("net: %s: address conflict: %s is also used by %02x:%02x:%02x:%02x:%02x:%02x\n",
                nif->name, ip4_str(spa, b), sha[0], sha[1], sha[2], sha[3], sha[4], sha[5]);
        pkt_free(p);
        return;
    }
    uint64_t now = net_now_ms();
    struct arp_entry *e = spa ? arp_find(nif, spa) : NULL;
    /* RFC 826 "merge": update an entry we already have, whoever the target is (this is
     * also how a gratuitous ARP moves an address to a new MAC). */
    if (e) {
        memcpy(e->mac, sha, 6);
        e->state = ARP_REACHABLE;
        e->expires = now + ARP_REACHABLE_MS;
        e->tries = 0;
        arp_flush_queue(e);
    }
    int for_us = nif->addr && tpa == nif->addr;
    if (for_us && spa && !e && spa != tpa) {
        e = arp_new(nif, spa);
        memcpy(e->mac, sha, 6);
        e->state = ARP_REACHABLE;
        e->expires = now + ARP_REACHABLE_MS;
    }
    if (for_us && op == ARP_REQUEST) arp_send(nif, ARP_REPLY, sha, spa, sha);
    pkt_free(p);
}

void arp_announce(struct netif *nif) {
    static const uint8_t zero[6];
    if (!nif->addr) return;
    arp_send(nif, ARP_REQUEST, zero, nif->addr, bcast_mac);  /* gratuitous: SPA == TPA */
}

int ether_output_ip(struct netif *nif, ip4_t nh, struct pkt *p) {
    if (nh == IP4_BROADCAST || (nif->broadcast && nh == nif->broadcast) || nh == IP4_ANY)
        return ether_send(nif, bcast_mac, ETH_P_IP, p);
    struct arp_entry *e = arp_find(nif, nh);
    uint64_t now = net_now_ms();
    if (e && e->state == ARP_REACHABLE && now < e->expires)
        return ether_send(nif, e->mac, ETH_P_IP, p);
    if (!e) e = arp_new(nif, nh);
    if (e->state != ARP_INCOMPLETE) {         /* new, or an expired REACHABLE entry */
        e->state = ARP_INCOMPLETE;
        e->tries = 1;
        e->expires = now + ARP_RETRY_MS;
        arp_send(nif, ARP_REQUEST, (const uint8_t[6]){ 0 }, nh, bcast_mac);
    }
    if (e->queue.count >= ARP_QUEUE_MAX) {     /* keep the newest packets */
        pkt_free(pktq_pop(&e->queue));
        net_ctr.arp_queue_drop++;
    }
    p->dst = nh;
    pktq_push(&e->queue, p);
    return 0;
}

void arp_timer(uint64_t now) {
    for (int i = 0; i < ARP_MAX; i++) {
        struct arp_entry *e = &cache[i];
        if (e->state == ARP_REACHABLE && now >= e->expires && !e->queue.head) {
            arp_release(e);
        } else if (e->state == ARP_INCOMPLETE && now >= e->expires) {
            if (e->tries >= ARP_RETRIES) {
                /* Nobody answered: tell every sender "host unreachable" (connect() then
                 * fails with EHOSTUNREACH, like Linux), drop the packets. */
                net_ctr.arp_fail++;
                struct pkt *q;
                while ((q = pktq_pop(&e->queue))) {
                    /* hard: a connection attempt fails now (after ~3 s), not after
                     * its SYN retries */
                    net_report_error(q->data, q->len, 113 /* EHOSTUNREACH */, 1);
                    pkt_free(q);
                }
                arp_release(e);
            } else {
                e->tries++;
                e->expires = now + ARP_RETRY_MS;
                arp_send(e->nif, ARP_REQUEST, (const uint8_t[6]){ 0 }, e->ip, bcast_mac);
            }
        }
    }
}

void arp_flush_netif(struct netif *nif) {
    for (int i = 0; i < ARP_MAX; i++)
        if (cache[i].state != ARP_FREE && cache[i].nif == nif) arp_release(&cache[i]);
}

/* For k36_netinfo(K36_NET_ARP). */
void arp_dump(void (*line)(void *ctx, const char *fmt, ...), void *ctx) {
    uint64_t now = net_now_ms();
    char b[16];
    for (int i = 0; i < ARP_MAX; i++) {
        struct arp_entry *e = &cache[i];
        if (e->state == ARP_FREE) continue;
        const uint8_t *m = e->mac;
        line(ctx, "%s %02x:%02x:%02x:%02x:%02x:%02x %s %s %lu\n", ip4_str(e->ip, b),
             m[0], m[1], m[2], m[3], m[4], m[5],
             e->state == ARP_REACHABLE ? "reachable" : "incomplete", e->nif->name,
             (unsigned long)(e->expires > now ? e->expires - now : 0));
    }
}
