/* TCP (RFC 793 / RFC 9293) with the RFC 1122 corrections, RFC 6298 retransmission timer,
 * RFC 5681 congestion control (slow start, congestion avoidance, fast retransmit / fast
 * recovery with the NewReno partial-ACK rule of RFC 6582), delayed ACKs, receiver and sender
 * silly-window avoidance (Nagle), zero-window probing, the MSS option, RFC 5961 checks
 * against blind RST/SYN injection, RFC 6528 initial sequence numbers.
 * Not implemented: window scaling, SACK, timestamps, keepalive probes, urgent data (the URG
 * flag and pointer are ignored), SYN cookies, path MTU discovery. See docs/network.md.
 *
 * Sequence numbers are 32-bit and wrap: every comparison goes through SEQ_LT & co., which
 * compare the signed 32-bit difference (valid while the numbers are less than 2^31 apart,
 * which the 64 KiB window guarantees).
 *
 * Ownership: a TCB with t->sk != NULL belongs to its socket and is freed only by
 * tcp_close() (the protocol just moves it to CLOSED and unhashes it). A TCB without a socket
 * is either a child in a listener's queue (freed by the listener) or an orphan (closed by
 * the user, finishing its FIN handshake or in TIME_WAIT), freed by the protocol itself. */
#include "net_internal.h"
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/proc.h>
#include <kernel/string.h>
#include <kernel/timer.h>

#define SEQ_LT(a, b) ((int32_t)((a) - (b)) < 0)
#define SEQ_LEQ(a, b) ((int32_t)((a) - (b)) <= 0)
#define SEQ_GT(a, b) ((int32_t)((a) - (b)) > 0)
#define SEQ_GEQ(a, b) ((int32_t)((a) - (b)) >= 0)
#define SEQ_MIN(a, b) (SEQ_LT(a, b) ? (a) : (b))
#define SEQ_MAX(a, b) (SEQ_GT(a, b) ? (a) : (b))
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))

#define TH_FIN 0x01
#define TH_SYN 0x02
#define TH_RST 0x04
#define TH_PSH 0x08
#define TH_ACK 0x10
#define TH_URG 0x20

#define TCP_HLEN 20
#define TCP_DEFAULT_MSS 536             /* RFC 1122 4.2.2.6: without an MSS option */
#define TCP_RTO_INIT 1000
#define TCP_RTO_MIN 200                 /* Linux's value; RFC 6298 suggests 1 s */
#define TCP_RTO_MAX 60000
#define TCP_SYN_RETRIES 5               /* 1+2+4+8+16+32 s = 63 s, then ETIMEDOUT */
#define TCP_SYNACK_RETRIES 3            /* embryonic connections live ~15 s */
#define TCP_DATA_RETRIES 12             /* then ETIMEDOUT (about 9 minutes with RTO_MAX) */
#define TCP_DELACK_MS 40
#define TCP_MSL_MS 30000                /* TIME_WAIT = 2 MSL = 60 s, as Linux */
#define TCP_FINWAIT2_MS 60000           /* orphaned FIN_WAIT_2 (Linux tcp_fin_timeout) */
#define TCP_PERSIST_MIN 200
#define TCP_PERSIST_MAX 60000
#define TCP_DEFAULT_BUF 65536
#define TCP_MAX_WINDOW 65535            /* no window scaling */
#define TCP_TCB_MAX 8192                /* all TCBs, TIME_WAIT included */
#define TCP_TIMEWAIT_MAX 4096
#define TCP_ORPHAN_MAX 1024
#define TCP_SYNQ_MAX 256
#define TCP_EPHEMERAL_LO 49152
#define TCP_EPHEMERAL_HI 65535

const char *const tcp_state_names[] = {
    "CLOSED", "LISTEN", "SYN_SENT", "SYN_RCVD", "ESTABLISHED", "FIN_WAIT_1", "FIN_WAIT_2",
    "CLOSE_WAIT", "CLOSING", "LAST_ACK", "TIME_WAIT",
};

static struct tcb *all_tcbs;
static struct tcb *listeners;
#define HASH_SIZE 512
static struct tcb *hash[HASH_SIZE];
static int ntcb, ntimewait, norphan;

int tcp_tcb_count(void) { return ntcb; }
int tcp_timewait_count(void) { return ntimewait; }
int tcp_orphan_count(void) { return norphan; }

static void tcp_set_state(struct tcb *t, int st);
static void tcp_destroy(struct tcb *t);

/* ---- uio and rings --------------------------------------------------------------------- */

size_t uio_resid(const struct uio *u) {
    size_t n = 0;
    for (int i = u->cur; i < u->niov; i++) n += iobuf_left(&u->iov[i]);
    return n;
}
size_t uio_done(const struct uio *u) {
    size_t n = 0;
    for (int i = 0; i < u->niov; i++) n += u->iov[i].done;
    return n;
}
int uio_put(struct uio *u, const void *src, size_t n) {
    const uint8_t *s = src;
    while (n) {
        while (u->cur < u->niov && !iobuf_left(&u->iov[u->cur])) u->cur++;
        if (u->cur >= u->niov) return 0;
        size_t c = MIN(n, iobuf_left(&u->iov[u->cur]));
        if (iobuf_put(&u->iov[u->cur], s, c) < 0) return -E_FAULT;
        s += c;
        n -= c;
    }
    return 0;
}
int uio_get(struct uio *u, void *dst, size_t n) {
    uint8_t *d = dst;
    while (n) {
        while (u->cur < u->niov && !iobuf_left(&u->iov[u->cur])) u->cur++;
        if (u->cur >= u->niov) return 0;
        size_t c = MIN(n, iobuf_left(&u->iov[u->cur]));
        if (iobuf_get(&u->iov[u->cur], d, c) < 0) return -E_FAULT;
        d += c;
        n -= c;
    }
    return 0;
}

int ring_alloc(struct ring *r, uint32_t size) {
    if (r->buf) return 0;
    if (sockbuf_charge(size) < 0) return -E_NOBUFS;
    r->buf = kmalloc(size);
    if (!r->buf) { sockbuf_uncharge(size); return -E_NOBUFS; }
    r->size = size;
    r->head = r->len = 0;
    return 0;
}
void ring_free(struct ring *r) {
    if (r->buf) { kfree(r->buf); sockbuf_uncharge(r->size); }
    r->buf = NULL;
    r->size = r->head = r->len = 0;
}
void ring_write_at(struct ring *r, uint32_t off, const void *src, uint32_t n) {
    uint32_t pos = (r->head + off) % r->size;
    uint32_t a = MIN(n, r->size - pos);
    memcpy(r->buf + pos, src, a);
    memcpy(r->buf, (const uint8_t *)src + a, n - a);
}
void ring_read_at(const struct ring *r, uint32_t off, void *dst, uint32_t n) {
    uint32_t pos = (r->head + off) % r->size;
    uint32_t a = MIN(n, r->size - pos);
    memcpy(dst, r->buf + pos, a);
    memcpy((uint8_t *)dst + a, r->buf, n - a);
}
int ring_put_uio(const struct ring *r, uint32_t off, struct uio *u, uint32_t n) {
    uint32_t pos = (r->head + off) % r->size;
    uint32_t a = MIN(n, r->size - pos);
    if (uio_put(u, r->buf + pos, a) < 0) return -E_FAULT;
    if (n > a && uio_put(u, r->buf, n - a) < 0) return -E_FAULT;
    return 0;
}
int ring_get_uio(struct ring *r, uint32_t off, struct uio *u, uint32_t n) {
    uint32_t pos = (r->head + off) % r->size;
    uint32_t a = MIN(n, r->size - pos);
    if (uio_get(u, r->buf + pos, a) < 0) return -E_FAULT;
    if (n > a && uio_get(u, r->buf, n - a) < 0) return -E_FAULT;
    return 0;
}
void ring_consume(struct ring *r, uint32_t n) {
    if (n > r->len) n = r->len;
    r->head = (r->head + n) % (r->size ? r->size : 1);
    r->len -= n;
}

/* ---- ISNs (RFC 6528): ISN = M + F(4-tuple, secret), M a 4 us clock ----------------------- */

static uint64_t isn_key[2];

static uint64_t rotl(uint64_t x, int b) { return (x << b) | (x >> (64 - b)); }
/* SipHash-2-4 of two 64-bit words. */
static uint64_t siphash(uint64_t m0, uint64_t m1) {
    uint64_t v0 = isn_key[0] ^ 0x736f6d6570736575ull, v1 = isn_key[1] ^ 0x646f72616e646f6dull;
    uint64_t v2 = isn_key[0] ^ 0x6c7967656e657261ull, v3 = isn_key[1] ^ 0x7465646279746573ull;
#define SIPROUND do { v0 += v1; v1 = rotl(v1, 13); v1 ^= v0; v0 = rotl(v0, 32); \
                      v2 += v3; v3 = rotl(v3, 16); v3 ^= v2; v0 += v3; v3 = rotl(v3, 21); \
                      v3 ^= v0; v2 += v1; v1 = rotl(v1, 17); v1 ^= v2; v2 = rotl(v2, 32); } while (0)
    uint64_t m[3] = { m0, m1, 16ull << 56 };
    for (int i = 0; i < 3; i++) { v3 ^= m[i]; SIPROUND; SIPROUND; v0 ^= m[i]; }
    v2 ^= 0xff;
    SIPROUND; SIPROUND; SIPROUND; SIPROUND;
#undef SIPROUND
    return v0 ^ v1 ^ v2 ^ v3;
}
static uint32_t tcp_isn(ip4_t la, uint16_t lp, ip4_t ra, uint16_t rp) {
    if (!isn_key[0]) { isn_key[0] = net_random() | 1; isn_key[1] = net_random(); }
    uint64_t f = siphash((uint64_t)la << 32 | ra, (uint64_t)lp << 16 | rp);
    return (uint32_t)(timer_ns() / 4000) + (uint32_t)f;
}

/* ---- tables ------------------------------------------------------------------------------- */

static unsigned hashfn(ip4_t la, uint16_t lp, ip4_t ra, uint16_t rp) {
    uint32_t h = la ^ (ra * 2654435761u) ^ ((uint32_t)lp << 16 | rp);
    h ^= h >> 15;
    h *= 0x2c1b3c6d;
    h ^= h >> 12;
    return h % HASH_SIZE;
}

static void tcb_hash(struct tcb *t) {
    if (t->hashed) return;
    unsigned h = hashfn(t->laddr, t->lport, t->raddr, t->rport);
    t->hnext = hash[h];
    hash[h] = t;
    t->hashed = 1;
}

static void tcb_unhash(struct tcb *t) {
    if (t->hashed == 1) {
        struct tcb **pp = &hash[hashfn(t->laddr, t->lport, t->raddr, t->rport)];
        while (*pp && *pp != t) pp = &(*pp)->hnext;
        if (*pp) *pp = t->hnext;
    } else if (t->hashed == 2) {
        struct tcb **pp = &listeners;
        while (*pp && *pp != t) pp = &(*pp)->hnext;
        if (*pp) *pp = t->hnext;
    }
    t->hashed = 0;
    t->hnext = NULL;
}

static struct tcb *tcb_lookup(ip4_t la, uint16_t lp, ip4_t ra, uint16_t rp) {
    for (struct tcb *t = hash[hashfn(la, lp, ra, rp)]; t; t = t->hnext)
        if (t->laddr == la && t->lport == lp && t->raddr == ra && t->rport == rp) return t;
    return NULL;
}

static struct tcb *listener_lookup(ip4_t la, uint16_t lp) {
    struct tcb *wild = NULL;
    for (struct tcb *t = listeners; t; t = t->hnext) {
        if (t->lport != lp) continue;
        if (t->laddr == la) return t;
        if (t->laddr == 0) wild = t;
    }
    return wild;
}

struct tcb *tcp_tcb_new(struct sock *sk) {
    if (ntcb >= TCP_TCB_MAX) return NULL;
    struct tcb *t = kzalloc(sizeof *t);
    if (!t) return NULL;
    t->sk = sk;
    t->state = TCP_CLOSED;
    t->rto = TCP_RTO_INIT;
    t->mss = TCP_DEFAULT_MSS;
    t->rcvbuf_size = sk && sk->rcvbuf ? sk->rcvbuf : TCP_DEFAULT_BUF;
    if (t->rcvbuf_size > TCP_DEFAULT_BUF) t->rcvbuf_size = TCP_DEFAULT_BUF;
    t->ssthresh = 1u << 30;
    t->syn_retries = TCP_SYN_RETRIES;
    t->gnext = all_tcbs;
    if (all_tcbs) all_tcbs->gprev = t;
    all_tcbs = t;
    ntcb++;
    return t;
}

void tcp_attach(struct tcb *t, struct sock *sk) {
    t->sk = sk;
    sk->tcb = t;
}

static void tcp_destroy(struct tcb *t) {
    tcb_unhash(t);
    if (t->state == TCP_TIME_WAIT) ntimewait--;
    if (t->orphan) { norphan--; t->orphan = 0; }
    ring_free(&t->sndbuf);
    ring_free(&t->rcvbuf);
    if (t->gprev) t->gprev->gnext = t->gnext; else all_tcbs = t->gnext;
    if (t->gnext) t->gnext->gprev = t->gprev;
    ntcb--;
    kfree(t);
}

int tcp_port_in_use(ip4_t addr, uint16_t port, int reuse) {
    for (struct tcb *t = all_tcbs; t; t = t->gnext) {
        if (!t->bound || t->lport != port) continue;
        if (addr && t->laddr && addr != t->laddr) continue;     /* different addresses */
        /* SO_REUSEADDR (Linux semantics): a new socket asking for reuse may share the port
         * with connections in TIME_WAIT and with sockets that also asked for reuse, but
         * never with a listener. */
        if (reuse && t->state != TCP_LISTEN && (t->reuseaddr || t->state == TCP_TIME_WAIT)) continue;
        return 1;
    }
    return 0;
}

int tcp_bind(struct tcb *t, ip4_t addr, uint16_t port, int reuse) {
    if (t->bound) return -E_INVAL;
    if (port == 0) {
        uint32_t range = TCP_EPHEMERAL_HI - TCP_EPHEMERAL_LO + 1;
        uint32_t start = (uint32_t)net_random() % range;
        for (uint32_t i = 0; i < range; i++) {
            uint16_t p = (uint16_t)(TCP_EPHEMERAL_LO + (start + i) % range);
            if (!tcp_port_in_use(addr, p, 0)) { port = p; break; }
        }
        if (!port) return -E_ADDRINUSE;
    } else if (tcp_port_in_use(addr, port, reuse)) {
        return -E_ADDRINUSE;
    }
    t->laddr = addr;
    t->lport = port;
    t->bound = 1;
    t->reuseaddr = reuse;
    return 0;
}

int tcp_listen(struct tcb *t, int backlog) {
    if (t->state != TCP_CLOSED && t->state != TCP_LISTEN) return -E_INVAL;
    if (!t->bound) {
        int r = tcp_bind(t, 0, 0, 0);
        if (r < 0) return r;
    }
    if (backlog < 1) backlog = 1;
    if (backlog > TCP_SYNQ_MAX) backlog = TCP_SYNQ_MAX;
    t->backlog = backlog;
    if (t->state == TCP_LISTEN) return 0;
    tcp_set_state(t, TCP_LISTEN);
    t->hnext = listeners;
    listeners = t;
    t->hashed = 2;
    return 0;
}

/* ---- the receive window ----------------------------------------------------------------- */

static uint32_t rcv_space(const struct tcb *t) {
    uint32_t s = t->rcvbuf.buf ? ring_space(&t->rcvbuf) : t->rcvbuf_size;
    return MIN(s, TCP_MAX_WINDOW);
}

/* The window to advertise: never move the right edge back (RFC 9293 3.8.6), and do not
 * advance it by tiny amounts (receiver-side silly window avoidance, RFC 1122 4.2.3.3). */
static uint32_t rcv_window(const struct tcb *t) {
    uint32_t space = rcv_space(t);
    uint32_t old = SEQ_GT(t->rcv_adv, t->rcv_nxt) ? t->rcv_adv - t->rcv_nxt : 0;
    if (space <= old) return old;
    uint32_t thresh = MIN(t->rcvbuf_size / 2, t->rcv_mss ? t->rcv_mss : TCP_DEFAULT_MSS);
    if (space - old < thresh && space < t->rcvbuf_size) return old;
    return space;
}

/* ---- segment output ------------------------------------------------------------------- */

/* Send one segment: data [seq, seq+len) out of the send buffer, flags, current ACK and
 * window. */
static int tcp_xmit(struct tcb *t, uint32_t seq, uint32_t len, uint8_t flags) {
    uint32_t optlen = (flags & TH_SYN) ? 4 : 0;
    struct pkt *p = pkt_alloc(TCP_HLEN + optlen + len);
    if (!p) return -E_NOBUFS;
    uint8_t *h = pkt_put(p, TCP_HLEN + optlen + len);
    put16(h, t->lport);
    put16(h + 2, t->rport);
    put32(h + 4, seq);
    /* Everything carries an ACK except our initial SYN. */
    if (!((flags & TH_SYN) && t->state == TCP_SYN_SENT)) flags |= TH_ACK;
    put32(h + 8, (flags & TH_ACK) ? t->rcv_nxt : 0);
    h[12] = (uint8_t)(((TCP_HLEN + optlen) / 4) << 4);
    h[13] = flags;
    uint32_t win = rcv_window(t);
    put16(h + 14, (uint16_t)win);
    h[16] = h[17] = 0;
    h[18] = h[19] = 0;
    if (optlen) {                        /* MSS option: kind 2, length 4 */
        h[20] = 2;
        h[21] = 4;
        put16(h + 22, (uint16_t)t->rcv_mss);
    }
    if (len) ring_read_at(&t->sndbuf, seq - t->snd_buf_seq, h + TCP_HLEN + optlen, len);
    uint32_t tl = TCP_HLEN + optlen + len;
    uint16_t c = csum_fold(csum_partial(h, tl, csum_pseudo(t->laddr, t->raddr, IPPROTO_TCP, tl)));
    memcpy(h + 16, &c, 2);
    if (flags & TH_ACK) {
        t->rcv_adv = t->rcv_nxt + win;
        t->ack_now = 0;
        t->t_delack = 0;
        t->unacked_bytes = 0;
    }
    net_ctr.tcp_out++;
    if (flags & TH_RST) net_ctr.tcp_rst_out++;
    struct ip_opts o = { t->sk ? t->sk->ttl : 0, t->sk ? t->sk->tos : 0, 1, 0, 0 };
    return ip_output(p, t->laddr, t->raddr, IPPROTO_TCP, &o);
}

/* A reply to a segment that has no connection (RFC 793 "reset generation"). */
static void tcp_send_reset(ip4_t src, uint16_t sport, ip4_t dst, uint16_t dport,
                           uint32_t seq, uint32_t ack, uint8_t flags) {
    struct pkt *p = pkt_alloc(TCP_HLEN);
    if (!p) return;
    uint8_t *h = pkt_put(p, TCP_HLEN);
    memset(h, 0, TCP_HLEN);
    put16(h, sport);
    put16(h + 2, dport);
    put32(h + 4, seq);
    put32(h + 8, ack);
    h[12] = 5 << 4;
    h[13] = flags;
    uint16_t c = csum_fold(csum_partial(h, TCP_HLEN, csum_pseudo(src, dst, IPPROTO_TCP, TCP_HLEN)));
    memcpy(h + 16, &c, 2);
    net_ctr.tcp_out++;
    net_ctr.tcp_rst_out++;
    ip_output(p, src, dst, IPPROTO_TCP, NULL);
}

static uint32_t flight(const struct tcb *t) { return t->snd_max - t->snd_una; }

static void rexmt_start(struct tcb *t) {
    uint32_t rto = t->rto << (t->backoff > 10 ? 10 : t->backoff);
    if (rto > TCP_RTO_MAX) rto = TCP_RTO_MAX;
    t->t_rexmt = net_now_ms() + rto;
}

/* Data bytes in the send buffer not yet sent at snd_nxt. */
static uint32_t unsent(const struct tcb *t) {
    uint32_t off = t->snd_nxt - t->snd_buf_seq;
    if (SEQ_LT(t->snd_nxt, t->snd_buf_seq)) return t->sndbuf.len;    /* SYN not yet acked */
    return off < t->sndbuf.len ? t->sndbuf.len - off : 0;
}

/* The heart of the sender: send whatever the windows, Nagle and the state allow; then a
 * pure ACK if one is owed. Called after user writes, after every input segment, and from
 * the timers. */
void tcp_output(struct tcb *t) {
    if (t->state == TCP_CLOSED || t->state == TCP_LISTEN || t->state == TCP_TIME_WAIT) {
        if (t->state == TCP_TIME_WAIT && t->ack_now) tcp_xmit(t, t->snd_nxt, 0, TH_ACK);
        return;
    }
    if (t->state == TCP_SYN_SENT || t->state == TCP_SYN_RCVD) {
        if (t->snd_nxt == t->iss) {
            tcp_xmit(t, t->iss, 0, t->state == TCP_SYN_SENT ? TH_SYN : TH_SYN | TH_ACK);
            if (t->backoff == 0) t->rtt_start = net_now_ms();     /* RTT sample (Karn) */
            t->snd_nxt = t->iss + 1;
            if (SEQ_GT(t->snd_nxt, t->snd_max)) t->snd_max = t->snd_nxt;
            if (!t->t_rexmt) rexmt_start(t);
        } else if (t->ack_now) {
            tcp_xmit(t, t->snd_nxt, 0, TH_ACK);
        }
        return;
    }
    int sent_any = 0;
    for (int guard = 0; guard < 256; guard++) {
        uint32_t win = MIN(t->snd_wnd, t->cwnd);
        uint32_t inflight = t->snd_nxt - t->snd_una;
        uint32_t usable = win > inflight ? win - inflight : 0;
        uint32_t avail = unsent(t);
        uint32_t len = MIN(avail, usable);
        len = MIN(len, t->mss);
        int fin = t->fin_queued && SEQ_LEQ(t->snd_nxt, t->fin_seq) && t->snd_nxt + len == t->fin_seq;
        int send = 0;
        if (len) {
            if (len == t->mss) send = 1;
            else if (len == avail && (t->nodelay || t->snd_nxt == t->snd_una)) send = 1;  /* Nagle */
            else if (len >= t->max_sndwnd / 2 && t->max_sndwnd) send = 1;
            else if (t->snd_nxt != t->snd_max) send = 1;      /* retransmitting after RTO */
            if (len == avail && fin) send = 1;
        } else if (fin && !avail) {
            send = 1;                       /* FIN alone */
        }
        if (!send) break;
        uint8_t flags = TH_ACK;
        if (fin && len == avail) flags |= TH_FIN;
        if (len && len == avail) flags |= TH_PSH;
        uint32_t seq = t->snd_nxt;
        if (tcp_xmit(t, seq, len, flags) < 0) break;   /* out of buffers: retry on a timer */
        sent_any = 1;
        if (len && seq == t->snd_max && !t->rtt_active) {   /* time new data only (Karn) */
            t->rtt_active = 1;
            t->rtt_seq = seq;
            t->rtt_start = net_now_ms();
        }
        t->snd_nxt += len + ((flags & TH_FIN) ? 1 : 0);
        if (SEQ_GT(t->snd_nxt, t->snd_max)) t->snd_max = t->snd_nxt;
        if (!t->t_rexmt) rexmt_start(t);
        t->t_persist = 0;
        if (flags & TH_FIN) break;
    }
    /* Zero window with data waiting and nothing in flight: probe (persist timer). */
    if (!sent_any && unsent(t) && t->snd_wnd == 0 && t->snd_nxt == t->snd_una &&
        !t->t_rexmt && !t->t_persist) {
        uint32_t iv = t->rto << (t->persist_backoff > 10 ? 10 : t->persist_backoff);
        iv = MAX(iv, TCP_PERSIST_MIN);
        iv = MIN(iv, TCP_PERSIST_MAX);
        t->t_persist = net_now_ms() + iv;
    }
    if (!sent_any && t->ack_now) tcp_xmit(t, t->snd_nxt, 0, TH_ACK);
}

/* ---- connection setup ------------------------------------------------------------------- */

static uint32_t route_mss(ip4_t dst) {
    struct netif *nif;
    ip4_t nh, src;
    if (route_lookup(dst, &nif, &nh, &src) < 0) return TCP_DEFAULT_MSS;
    return nif->mtu - 40;
}

int tcp_connect(struct tcb *t, ip4_t dst, uint16_t port) {
    struct netif *nif;
    ip4_t nh, src;
    int r = route_lookup(dst, &nif, &nh, &src);
    if (r < 0) return r;
    if (!t->bound) {
        /* Ephemeral port with a unique 4-tuple. */
        uint32_t range = TCP_EPHEMERAL_HI - TCP_EPHEMERAL_LO + 1;
        uint32_t start = (uint32_t)net_random() % range;
        uint16_t found = 0;
        for (uint32_t i = 0; i < range && !found; i++) {
            uint16_t p = (uint16_t)(TCP_EPHEMERAL_LO + (start + i) % range);
            if (!tcp_port_in_use(0, p, 0) && !tcb_lookup(src, p, dst, port)) found = p;
        }
        if (!found) return -E_ADDRNOTAVAIL;
        t->lport = found;
        t->bound = 1;
    }
    if (!t->laddr) t->laddr = src;
    if (tcb_lookup(t->laddr, t->lport, dst, port)) return -E_ADDRINUSE;
    t->raddr = dst;
    t->rport = port;
    /* a fresh start (the TCB may be reused after a failed attempt) */
    t->backoff = 0; t->error = 0; t->soft_error = 0; t->reset = 0; t->rto = TCP_RTO_INIT;
    t->srtt8 = t->rttvar4 = 0; t->rtt_active = 0; t->fin_queued = 0; t->fin_rcvd = 0;
    t->t_rexmt = t->t_persist = t->t_delack = t->t_2msl = t->t_finwait2 = 0;
    t->irs = t->rcv_nxt = t->rcv_adv = 0; t->nooo = 0; t->ooo_fin = 0;
    t->rcv_mss = nif->mtu - 40;
    t->mss = MIN(TCP_DEFAULT_MSS, t->rcv_mss);
    t->iss = tcp_isn(t->laddr, t->lport, t->raddr, t->rport);
    t->snd_una = t->snd_nxt = t->snd_max = t->iss;
    t->snd_buf_seq = t->iss + 1;
    if (t->sk && t->sk->syncnt) t->syn_retries = t->sk->syncnt;
    tcp_set_state(t, TCP_SYN_SENT);
    tcb_hash(t);
    net_ctr.tcp_active++;
    tcp_output(t);
    return 0;
}

static int tcp_established_setup(struct tcb *t) {
    if (ring_alloc(&t->rcvbuf, t->rcvbuf_size) < 0) return -E_NOBUFS;
    /* RFC 3390 initial window. */
    t->cwnd = MIN(4 * t->mss, MAX(2 * t->mss, 4380u));
    t->was_established = 1;
    return 0;
}

/* ---- state changes ------------------------------------------------------------------------- */

static void tcp_set_state(struct tcb *t, int st) {
    if (t->state == TCP_TIME_WAIT) ntimewait--;
    t->state = st;
    if (st == TCP_TIME_WAIT) {
        ntimewait++;
        /* TIME_WAIT has its own limit; it does not count as an orphan any more */
        if (t->orphan) { norphan--; t->orphan = 0; }
        t->t_rexmt = t->t_persist = t->t_delack = t->t_finwait2 = 0;
        /* Bounded: past TCP_TIMEWAIT_MAX, orphans skip TIME_WAIT (expire at the next tick). */
        t->t_2msl = net_now_ms() + (ntimewait > TCP_TIMEWAIT_MAX && !t->sk ? 1 : 2 * TCP_MSL_MS);
        /* Nothing more will be sent or read: give the memory back now. */
        if (!t->sk) { ring_free(&t->sndbuf); ring_free(&t->rcvbuf); }
    }
    if (t->sk) sock_wake(t->sk);
}

/* The connection is over (reset, timeout, last ACK, 2MSL): err = 0 or positive errno for the
 * user. Sockets keep their TCB in CLOSED; orphans and unaccepted children are freed. */
static void tcp_drop(struct tcb *t, int err) {
    if (err) t->error = err;
    t->t_rexmt = t->t_persist = t->t_delack = t->t_2msl = t->t_finwait2 = 0;
    tcb_unhash(t);
    if (t->state == TCP_TIME_WAIT) ntimewait--;
    t->state = TCP_CLOSED;
    if (t->parent) {                        /* in a listener's queue */
        struct tcb *l = t->parent;
        struct tcb **pp = t->inq == 1 ? &l->synq : &l->acceptq;
        while (*pp && *pp != t) pp = &(*pp)->qnext;
        if (*pp) *pp = t->qnext;
        if (t->inq == 1) l->nsyn--; else l->naccept--;
        t->parent = NULL;
        tcp_destroy(t);
        return;
    }
    if (t->sk) {
        sock_wake(t->sk);
        return;
    }
    tcp_destroy(t);                         /* an orphan: nobody else refers to it */
}

/* ---- timers -------------------------------------------------------------------------------- */

static void tcp_rexmt_timeout(struct tcb *t) {
    t->t_rexmt = 0;
    net_ctr.tcp_timeouts++;
    int limit = t->state == TCP_SYN_SENT ? t->syn_retries
              : t->state == TCP_SYN_RCVD ? TCP_SYNACK_RETRIES : TCP_DATA_RETRIES;
    if (t->backoff >= limit) {
        int err = t->soft_error ? t->soft_error : E_TIMEDOUT;
        tcp_drop(t, err);
        return;
    }
    t->backoff++;
    /* RFC 5681 (4): one segment, ssthresh = max(FlightSize / 2, 2*SMSS) */
    uint32_t fs = flight(t);
    t->ssthresh = MAX(fs / 2, 2 * t->mss);
    t->cwnd = t->mss;
    t->dupacks = 0;
    t->in_recovery = 0;
    t->rtt_active = 0;                      /* Karn: no sample from a retransmission */
    t->snd_nxt = t->snd_una;                /* go back N */
    net_ctr.tcp_rexmt++;
    tcp_output(t);
    if (!t->t_rexmt && t->snd_nxt != t->snd_una) rexmt_start(t);
}

static void tcp_persist_timeout(struct tcb *t) {
    t->t_persist = 0;
    if (t->snd_wnd || !unsent(t)) return;
    /* Zero-window probe: a segment with an old sequence number (snd_una - 1) and no data
     * makes the receiver answer with an ACK carrying its current window (the probe Linux
     * sends); it never puts our sequence space out of step. */
    net_ctr.tcp_probes++;
    tcp_xmit(t, t->snd_una - 1, 0, TH_ACK);
    if (t->persist_backoff < 10) t->persist_backoff++;
    uint32_t iv = t->rto << t->persist_backoff;
    iv = MAX(iv, TCP_PERSIST_MIN);
    t->t_persist = net_now_ms() + MIN(iv, TCP_PERSIST_MAX);
}

void tcp_timer(uint64_t now) {
    struct tcb *t = all_tcbs, *next;
    for (; t; t = next) {
        next = t->gnext;
        if (t->t_2msl && now >= t->t_2msl) { t->t_2msl = 0; tcp_drop(t, 0); continue; }
        if (t->t_finwait2 && now >= t->t_finwait2) { t->t_finwait2 = 0; tcp_drop(t, 0); continue; }
        if (t->t_rexmt && now >= t->t_rexmt) {
            /* tcp_drop may free t; the global list keeps `next` valid because only t goes */
            tcp_rexmt_timeout(t);
            continue;
        }
        if (t->t_persist && now >= t->t_persist) tcp_persist_timeout(t);
        if (t->t_delack && now >= t->t_delack) {
            t->t_delack = 0;
            t->ack_now = 1;
            tcp_output(t);
        }
    }
}

/* ---- input ------------------------------------------------------------------------------------ */

struct seg {
    uint32_t seq, ack, len;           /* len = data bytes */
    uint16_t wnd;
    uint8_t flags;
    uint16_t mss;                     /* from the MSS option, 0 if none */
    uint8_t *data;
};

static void parse_options(const uint8_t *o, uint32_t len, struct seg *s) {
    uint32_t i = 0;
    while (i < len) {
        uint8_t kind = o[i];
        if (kind == 0) break;                 /* end of options */
        if (kind == 1) { i++; continue; }     /* NOP */
        if (i + 1 >= len) break;
        uint8_t ol = o[i + 1];
        if (ol < 2 || i + ol > len) break;    /* malformed: ignore the rest */
        if (kind == 2 && ol == 4) s->mss = get16(o + i + 2);
        i += ol;
    }
}

/* RTT sample (RFC 6298 2.2 / 2.3). */
static void rtt_update(struct tcb *t, uint32_t r) {
    if (r == 0) r = 1;
    if (t->srtt8 == 0) {
        t->srtt8 = (int32_t)r << 3;
        t->rttvar4 = (int32_t)r << 1;
    } else {
        int32_t delta = (int32_t)r - (t->srtt8 >> 3);
        t->srtt8 += delta;
        if (t->srtt8 <= 0) t->srtt8 = 1;
        if (delta < 0) delta = -delta;
        t->rttvar4 += delta - (t->rttvar4 >> 2);
        if (t->rttvar4 <= 0) t->rttvar4 = 1;
    }
    uint32_t rto = (uint32_t)(t->srtt8 >> 3) + (uint32_t)MAX(10, t->rttvar4);
    t->rto = MIN(MAX(rto, TCP_RTO_MIN), TCP_RTO_MAX);
}

/* Merge received out-of-order ranges that rcv_nxt has reached. */
static void ooo_advance(struct tcb *t) {
    int changed = 1;
    while (changed) {
        changed = 0;
        for (int i = 0; i < t->nooo; i++) {
            if (SEQ_LEQ(t->ooo[i].start, t->rcv_nxt)) {
                if (SEQ_GT(t->ooo[i].end, t->rcv_nxt)) {
                    uint32_t add = t->ooo[i].end - t->rcv_nxt;
                    t->rcvbuf.len += add;
                    t->rcv_nxt += add;
                }
                t->ooo[i] = t->ooo[--t->nooo];
                changed = 1;
                break;
            }
        }
    }
}

static void ooo_insert(struct tcb *t, uint32_t start, uint32_t end) {
    /* merge with overlapping/adjacent ranges */
    for (int i = 0; i < t->nooo; i++) {
        if (SEQ_LEQ(start, t->ooo[i].end) && SEQ_GEQ(end, t->ooo[i].start)) {
            start = SEQ_MIN(start, t->ooo[i].start);
            end = SEQ_MAX(end, t->ooo[i].end);
            t->ooo[i] = t->ooo[--t->nooo];
            i = -1;
        }
    }
    if (t->nooo < TCP_OOO_MAX) t->ooo[t->nooo++] = (typeof(t->ooo[0])){ start, end };
    /* else: drop the range (its bytes stay in the ring but are not counted; the sender
     * retransmits them) */
}

/* Accept the in-window part of the data (already trimmed to [rcv_nxt, rcv_nxt + space)). */
static void tcp_data(struct tcb *t, struct seg *s) {
    if (!s->len) return;
    if (!t->rcvbuf.buf) return;
    uint32_t off = s->seq - t->rcv_nxt;           /* 0 for in-order data */
    uint32_t space = ring_space(&t->rcvbuf);
    if (off >= space) return;
    uint32_t n = MIN(s->len, space - off);
    ring_write_at(&t->rcvbuf, t->rcvbuf.len + off, s->data, n);
    if (off == 0) {
        t->rcvbuf.len += n;
        t->rcv_nxt += n;
        int had_ooo = t->nooo > 0;
        ooo_advance(t);
        t->unacked_bytes += n;
        /* Delayed ACK (RFC 1122 4.2.3.2): every second full-sized segment at once, else
         * within TCP_DELACK_MS; at once when this filled a hole (RFC 5681 4.2). */
        if (had_ooo || t->unacked_bytes >= 2 * t->rcv_mss) t->ack_now = 1;
        else if (!t->t_delack) t->t_delack = net_now_ms() + TCP_DELACK_MS;
        if (t->sk) sock_wake(t->sk);
    } else {
        net_ctr.tcp_ooo++;
        ooo_insert(t, s->seq, s->seq + n);
        t->ack_now = 1;                           /* duplicate ACK for fast retransmit */
    }
}

static void tcp_fin(struct tcb *t) {
    t->rcv_nxt++;
    t->fin_rcvd = 1;
    t->ack_now = 1;
    switch (t->state) {
    case TCP_SYN_RCVD: case TCP_ESTABLISHED: tcp_set_state(t, TCP_CLOSE_WAIT); break;
    case TCP_FIN_WAIT_1:
        tcp_set_state(t, SEQ_GT(t->snd_una, t->fin_seq) && t->fin_queued ? TCP_TIME_WAIT : TCP_CLOSING);
        break;
    case TCP_FIN_WAIT_2: tcp_set_state(t, TCP_TIME_WAIT); break;
    default: break;
    }
    if (t->sk) sock_wake(t->sk);
}

/* A new connection request on listener l. */
static void tcp_listen_input(struct tcb *l, struct netif *nif, struct seg *s, ip4_t src,
                             uint16_t sport, ip4_t dst, uint16_t dport) {
    (void)nif;
    if (s->flags & TH_RST) return;
    if (s->flags & TH_ACK) {
        tcp_send_reset(dst, dport, src, sport, s->ack, 0, TH_RST);
        return;
    }
    if (!(s->flags & TH_SYN) || (s->flags & TH_FIN)) return;
    if (l->naccept >= l->backlog) { net_ctr.tcp_synq_drop++; return; }   /* accept queue full */
    int synmax = MIN(MAX(l->backlog * 2, 16), TCP_SYNQ_MAX);
    if (l->nsyn >= synmax) {
        /* SYN queue full (a SYN flood?): evict the oldest embryonic connection that has
         * already had its SYN-ACK retransmitted - a real client answers the first one. */
        struct tcb *old = NULL;
        for (struct tcb *c = l->synq; c; c = c->qnext) if (c->backoff > 0) old = c;
        net_ctr.tcp_synq_drop++;
        if (!old) return;
        tcp_drop(old, 0);
    }
    struct tcb *c = tcp_tcb_new(NULL);
    if (!c) { net_ctr.tcp_synq_drop++; return; }
    c->laddr = dst;
    c->lport = dport;
    c->raddr = src;
    c->rport = sport;
    c->bound = 1;
    c->reuseaddr = l->reuseaddr;
    c->rcvbuf_size = l->rcvbuf_size;
    c->nodelay = l->nodelay;
    c->rcv_mss = route_mss(src);
    if (c->rcv_mss > 65495) c->rcv_mss = 65495;
    c->mss = s->mss ? MIN(s->mss, c->rcv_mss) : MIN(TCP_DEFAULT_MSS, c->rcv_mss);
    if (c->mss < 64) c->mss = 64;
    c->irs = s->seq;
    c->rcv_nxt = s->seq + 1;
    c->rcv_adv = c->rcv_nxt;
    c->iss = tcp_isn(dst, dport, src, sport);
    c->snd_una = c->snd_nxt = c->snd_max = c->iss;
    c->snd_buf_seq = c->iss + 1;
    c->snd_wnd = s->wnd;
    c->snd_wl1 = s->seq;
    c->snd_wl2 = c->iss;
    c->state = TCP_SYN_RCVD;
    c->parent = l;
    c->inq = 1;
    c->qnext = l->synq;
    l->synq = c;
    l->nsyn++;
    tcb_hash(c);
    net_ctr.tcp_passive++;
    tcp_output(c);                             /* SYN-ACK */
}

/* Move an established child from the SYN queue to the accept queue (FIFO at the tail). */
static void child_ready(struct tcb *c) {
    struct tcb *l = c->parent;
    struct tcb **pp = &l->synq;
    while (*pp && *pp != c) pp = &(*pp)->qnext;
    if (*pp) *pp = c->qnext;
    l->nsyn--;
    c->qnext = NULL;
    pp = &l->acceptq;
    while (*pp) pp = &(*pp)->qnext;
    *pp = c;
    c->inq = 2;
    l->naccept++;
    if (l->sk) sock_wake(l->sk);
}

static void tcp_ack(struct tcb *t, struct seg *s) {
    uint32_t ack = s->ack;
    if (SEQ_GT(ack, t->snd_max)) {             /* ACK of data never sent */
        t->ack_now = 1;
        return;
    }
    if (SEQ_LT(ack, t->snd_una)) return;       /* old duplicate */
    /* Window update (RFC 9293 3.10.7.4): only from a newer segment. */
    int wupdate = SEQ_LT(t->snd_wl1, s->seq) || (t->snd_wl1 == s->seq && SEQ_LEQ(t->snd_wl2, ack));
    if (ack == t->snd_una) {
        /* Duplicate ACK (RFC 5681 2): no data, no window change, data outstanding. */
        if (s->len == 0 && !(s->flags & (TH_SYN | TH_FIN)) && s->wnd == t->snd_wnd &&
            t->snd_max != t->snd_una) {
            net_ctr.tcp_dup++;
            t->dupacks++;
            if (t->dupacks == 3 && !t->in_recovery) {
                /* Fast retransmit + fast recovery (RFC 5681 3.2, RFC 6582). */
                net_ctr.tcp_fast_rexmt++;
                t->ssthresh = MAX(flight(t) / 2, 2 * t->mss);
                t->recover = t->snd_max;
                t->in_recovery = 1;
                uint32_t len = MIN(t->mss, t->snd_max - t->snd_una);
                uint32_t dlen = MIN(len, t->sndbuf.len);
                uint8_t fl = TH_ACK;
                if (t->fin_queued && t->snd_una + dlen == t->fin_seq && len > dlen) fl |= TH_FIN;
                tcp_xmit(t, t->snd_una, dlen, fl);
                t->rtt_active = 0;
                t->cwnd = t->ssthresh + 3 * t->mss;
                rexmt_start(t);
            } else if (t->dupacks > 3 && t->in_recovery) {
                t->cwnd += t->mss;               /* inflate: a segment left the network */
            }
        }
    } else {
        /* New data acknowledged. */
        uint32_t acked = ack - t->snd_una;
        if (t->rtt_active && SEQ_GT(ack, t->rtt_seq)) {
            rtt_update(t, (uint32_t)(net_now_ms() - t->rtt_start));
            t->rtt_active = 0;
        }
        t->backoff = 0;
        if (t->in_recovery) {
            if (SEQ_GEQ(ack, t->recover)) {      /* full ACK: leave fast recovery */
                t->in_recovery = 0;
                t->cwnd = MIN(t->ssthresh, flight(t) - acked + t->mss);
                if (t->cwnd < t->mss) t->cwnd = t->mss;
            } else {                             /* partial ACK: retransmit the next hole */
                uint32_t len = MIN(t->mss, t->snd_max - ack);
                uint32_t off = ack - t->snd_buf_seq;
                uint32_t dlen = off < t->sndbuf.len ? MIN(len, t->sndbuf.len - off) : 0;
                /* advance the buffer first so tcp_xmit reads the right bytes */
                t->snd_una = ack;
                uint32_t drop = SEQ_GT(ack, t->snd_buf_seq) ? MIN(ack - t->snd_buf_seq, t->sndbuf.len) : 0;
                ring_consume(&t->sndbuf, drop);
                t->snd_buf_seq += drop;
                if (dlen) tcp_xmit(t, ack, dlen, TH_ACK);
                t->cwnd = t->cwnd > acked ? t->cwnd - acked + t->mss : t->mss;
                net_ctr.tcp_fast_rexmt++;
            }
        } else if (t->cwnd < t->ssthresh) {
            t->cwnd += MIN(acked, t->mss);       /* slow start */
        } else {
            t->cwnd += MAX(1u, t->mss * t->mss / t->cwnd);   /* congestion avoidance */
        }
        if (t->cwnd > (1u << 24)) t->cwnd = 1u << 24;
        t->dupacks = 0;
        /* Drop acknowledged bytes from the send buffer. */
        uint32_t end_data = t->snd_buf_seq + t->sndbuf.len;
        uint32_t upto = SEQ_MIN(ack, end_data);
        if (SEQ_GT(upto, t->snd_buf_seq)) {
            ring_consume(&t->sndbuf, upto - t->snd_buf_seq);
            t->snd_buf_seq = upto;
        }
        t->snd_una = ack;
        if (SEQ_LT(t->snd_nxt, t->snd_una)) t->snd_nxt = t->snd_una;
        if (t->snd_una == t->snd_max) t->t_rexmt = 0;
        else rexmt_start(t);
        t->persist_backoff = 0;
        if (t->sk) sock_wake(t->sk);             /* room in the send buffer */
    }
    if (wupdate) {
        t->snd_wnd = s->wnd;
        t->snd_wl1 = s->seq;
        t->snd_wl2 = ack;
        if (t->snd_wnd > t->max_sndwnd) t->max_sndwnd = t->snd_wnd;
        if (t->snd_wnd) t->t_persist = 0;
    }
}

static int fin_acked(const struct tcb *t) {
    return t->fin_queued && SEQ_GT(t->snd_una, t->fin_seq);
}

void tcp_input(struct netif *nif, struct pkt *p, ip4_t src, ip4_t dst) {
    net_ctr.tcp_in++;
    if (p->len < TCP_HLEN) goto bad;
    uint8_t *h = p->data;
    uint32_t hl = (uint32_t)(h[12] >> 4) * 4;
    if (hl < TCP_HLEN || hl > p->len) goto bad;
    if (csum_fold(csum_partial(h, p->len, csum_pseudo(src, dst, IPPROTO_TCP, p->len))) != 0) goto bad;
    struct seg s;
    memset(&s, 0, sizeof s);
    uint16_t sport = get16(h), dport = get16(h + 2);
    s.seq = get32(h + 4);
    s.ack = get32(h + 8);
    s.flags = h[13] & 0x3f;
    s.wnd = get16(h + 14);
    s.data = h + hl;
    s.len = p->len - hl;
    if (s.flags & TH_SYN) parse_options(h + TCP_HLEN, hl - TCP_HLEN, &s);
    if (sport == 0 || dport == 0) goto drop;
    /* SYN+RST and SYN+FIN are nonsense (scans, fuzzers): drop. */
    if ((s.flags & TH_SYN) && (s.flags & (TH_RST | TH_FIN))) goto drop;

    struct tcb *t = tcb_lookup(dst, dport, src, sport);
    if (t && t->state == TCP_TIME_WAIT && (s.flags & TH_SYN) && !(s.flags & TH_ACK) &&
        SEQ_GT(s.seq, t->rcv_nxt)) {
        /* RFC 1122 4.2.2.13: a new SYN may reopen a connection in TIME_WAIT. */
        tcp_drop(t, 0);
        t = NULL;
    }
    if (!t) {
        struct tcb *l = listener_lookup(dst, dport);
        if (l) {
            tcp_listen_input(l, nif, &s, src, sport, dst, dport);
            goto drop;
        }
        /* No connection: RST (RFC 793 p.36), never in answer to a RST. */
        if (!(s.flags & TH_RST)) {
            if (s.flags & TH_ACK) tcp_send_reset(dst, dport, src, sport, s.ack, 0, TH_RST);
            else tcp_send_reset(dst, dport, src, sport, 0,
                                s.seq + s.len + ((s.flags & TH_SYN) ? 1 : 0) + ((s.flags & TH_FIN) ? 1 : 0),
                                TH_RST | TH_ACK);
        }
        goto drop;
    }
    if (s.flags & TH_RST) net_ctr.tcp_rst_in++;

    /* ---- SYN_SENT (RFC 9293 3.10.7.3) ---- */
    if (t->state == TCP_SYN_SENT) {
        int ack_ok = 0;
        if (s.flags & TH_ACK) {
            if (SEQ_LEQ(s.ack, t->iss) || SEQ_GT(s.ack, t->snd_max)) {
                if (!(s.flags & TH_RST)) tcp_send_reset(dst, dport, src, sport, s.ack, 0, TH_RST);
                goto drop;
            }
            ack_ok = 1;
        }
        if (s.flags & TH_RST) {
            if (ack_ok) { t->reset = 1; tcp_drop(t, E_CONNREFUSED); }
            goto drop;
        }
        if (!(s.flags & TH_SYN)) goto drop;
        t->irs = s.seq;
        t->rcv_nxt = s.seq + 1;
        t->rcv_adv = t->rcv_nxt;
        if (s.mss) t->mss = MIN(s.mss, t->rcv_mss);
        if (t->mss < 64) t->mss = 64;
        if (ack_ok) {
            t->snd_una = s.ack;
            t->t_rexmt = 0;
            if (t->backoff == 0) rtt_update(t, (uint32_t)(net_now_ms() - t->rtt_start));
            t->rtt_active = 0;
            t->backoff = 0;
            t->snd_wnd = s.wnd;
            t->max_sndwnd = s.wnd;
            t->snd_wl1 = s.seq;
            t->snd_wl2 = s.ack;
            if (tcp_established_setup(t) < 0) {
                tcp_send_reset(dst, dport, src, sport, s.ack, 0, TH_RST);
                tcp_drop(t, E_NOBUFS);
                goto drop;
            }
            tcp_set_state(t, TCP_ESTABLISHED);
            t->ack_now = 1;
            /* data in the SYN-ACK: rare; trim and accept like any segment */
            s.seq++;
            if (s.len) {
                uint32_t space = rcv_space(t);
                if (s.len > space) s.len = space;
                tcp_data(t, &s);
            }
            if (s.flags & TH_FIN) tcp_fin(t);
            tcp_output(t);
        } else {
            /* Simultaneous open: send SYN-ACK, wait for its ACK. */
            tcp_set_state(t, TCP_SYN_RCVD);
            t->snd_nxt = t->iss;
            t->snd_wnd = s.wnd;
            t->snd_wl1 = s.seq;
            tcp_output(t);
        }
        goto drop;
    }

    /* ---- synchronized states and SYN_RCVD (RFC 9293 3.10.7.4) ---- */
    if (t->state == TCP_SYN_RCVD && (s.flags & TH_SYN) && !(s.flags & TH_ACK) && s.seq == t->irs) {
        t->snd_nxt = t->iss;                     /* retransmitted SYN: resend the SYN-ACK */
        tcp_output(t);
        goto drop;
    }
    /* First: is the sequence number acceptable? */
    uint32_t wnd = rcv_space(t);
    uint32_t seglen = s.len + ((s.flags & TH_SYN) ? 1 : 0) + ((s.flags & TH_FIN) ? 1 : 0);
    int acceptable;
    if (seglen == 0)
        acceptable = wnd == 0 ? s.seq == t->rcv_nxt
                              : SEQ_GEQ(s.seq, t->rcv_nxt) && SEQ_LT(s.seq, t->rcv_nxt + wnd);
    else
        acceptable = wnd == 0 ? 0
                   : (SEQ_GEQ(s.seq, t->rcv_nxt) && SEQ_LT(s.seq, t->rcv_nxt + wnd)) ||
                     (SEQ_GEQ(s.seq + seglen - 1, t->rcv_nxt) && SEQ_LT(s.seq + seglen - 1, t->rcv_nxt + wnd));
    /* A zero window still accepts ACKs and RSTs at rcv_nxt; data then waits. */
    if (!acceptable && wnd == 0 && s.seq == t->rcv_nxt) acceptable = 1;
    if (!acceptable) {
        if (!(s.flags & TH_RST)) {
            net_ctr.tcp_dup++;
            t->ack_now = 1;
            if (t->state == TCP_TIME_WAIT) tcp_xmit(t, t->snd_nxt, 0, TH_ACK);
            else tcp_output(t);
        }
        goto drop;
    }
    /* Trim to the window: drop what we already have at the front, what does not fit at
     * the back (the FIN goes with the back). */
    if (SEQ_LT(s.seq, t->rcv_nxt)) {
        uint32_t d = t->rcv_nxt - s.seq;
        if (s.flags & TH_SYN) { s.flags &= (uint8_t)~TH_SYN; s.seq++; d--; }
        if (d > s.len) d = s.len;
        s.data += d;
        s.len -= d;
        s.seq += d;
        if (d) t->ack_now = 1;                    /* a retransmission we had: re-ACK */
    }
    if (SEQ_GT(s.seq + s.len, t->rcv_nxt + wnd)) {
        uint32_t keep = t->rcv_nxt + wnd - s.seq;
        if (SEQ_LT(t->rcv_nxt + wnd, s.seq)) keep = 0;
        if (keep < s.len) { s.len = keep; s.flags &= (uint8_t)~TH_FIN; t->ack_now = 1; }
    }

    /* Second: RST (RFC 5961 3.2: only an exact match resets, in-window gets a challenge). */
    if (s.flags & TH_RST) {
        if (s.seq != t->rcv_nxt) {
            net_ctr.tcp_challenge_ack++;
            tcp_xmit(t, t->snd_nxt, 0, TH_ACK);
            goto drop;
        }
        switch (t->state) {
        case TCP_SYN_RCVD:
            if (t->parent) { tcp_drop(t, 0); goto drop; }     /* passive open: forget it */
            t->reset = 1;
            tcp_drop(t, E_CONNREFUSED);
            goto drop;
        case TCP_ESTABLISHED: case TCP_FIN_WAIT_1: case TCP_FIN_WAIT_2: case TCP_CLOSE_WAIT:
            /* Linux (tcp_reset): after the peer's FIN the user can only still write, so the
             * error is EPIPE (with SIGPIPE), otherwise ECONNRESET. */
            t->reset = 1;
            tcp_drop(t, t->state == TCP_CLOSE_WAIT ? E_PIPE : E_CONNRESET);
            goto drop;
        default:                                   /* CLOSING, LAST_ACK, TIME_WAIT */
            tcp_drop(t, 0);
            goto drop;
        }
    }
    /* Fourth: SYN in a synchronized state (RFC 5961 4): challenge ACK. */
    if (s.flags & TH_SYN) {
        net_ctr.tcp_challenge_ack++;
        tcp_xmit(t, t->snd_nxt, 0, TH_ACK);
        goto drop;
    }
    /* Fifth: the ACK field. */
    if (!(s.flags & TH_ACK)) goto drop;
    if (t->state == TCP_SYN_RCVD) {
        if (SEQ_LEQ(s.ack, t->snd_una) || SEQ_GT(s.ack, t->snd_max)) {
            tcp_send_reset(dst, dport, src, sport, s.ack, 0, TH_RST);
            goto drop;
        }
        if (tcp_established_setup(t) < 0) {
            tcp_send_reset(dst, dport, src, sport, s.ack, 0, TH_RST);
            tcp_drop(t, E_NOBUFS);
            goto drop;
        }
        t->snd_una = s.ack;
        t->t_rexmt = 0;
        if (t->backoff == 0) rtt_update(t, (uint32_t)(net_now_ms() - t->rtt_start));
        t->backoff = 0;
        t->snd_wnd = s.wnd;
        t->max_sndwnd = s.wnd;
        t->snd_wl1 = s.seq;
        t->snd_wl2 = s.ack;
        tcp_set_state(t, TCP_ESTABLISHED);
        if (t->parent) child_ready(t);
    } else {
        tcp_ack(t, &s);
    }
    switch (t->state) {
    case TCP_FIN_WAIT_1:
        if (fin_acked(t)) {
            tcp_set_state(t, TCP_FIN_WAIT_2);
            if (!t->sk) t->t_finwait2 = net_now_ms() + TCP_FINWAIT2_MS;
        }
        break;
    case TCP_CLOSING:
        if (fin_acked(t)) tcp_set_state(t, TCP_TIME_WAIT);
        break;
    case TCP_LAST_ACK:
        if (fin_acked(t)) { tcp_drop(t, 0); goto drop; }
        break;
    case TCP_TIME_WAIT:
        if (s.flags & TH_FIN) {                  /* the peer did not get our ACK of its FIN */
            t->t_2msl = net_now_ms() + 2 * TCP_MSL_MS;
            tcp_xmit(t, t->snd_nxt, 0, TH_ACK);
        }
        goto drop;
    default:
        break;
    }
    /* Seventh: data. Data after the user closed the socket (or shut the read side) has
     * nowhere to go: RFC 2525 2.17 / Linux answer with RST. */
    if (s.len && (t->state == TCP_ESTABLISHED || t->state == TCP_FIN_WAIT_1 || t->state == TCP_FIN_WAIT_2)) {
        if (!t->sk && !t->parent) {
            tcp_xmit(t, t->snd_nxt, 0, TH_RST);
            t->reset = 1;
            tcp_drop(t, 0);
            goto drop;
        }
        tcp_data(t, &s);
    }
    /* Eighth: FIN, in order only (an early FIN is remembered until the gap is filled). */
    if (s.flags & TH_FIN) {
        uint32_t fseq = s.seq + s.len;
        if (fseq == t->rcv_nxt && !t->fin_rcvd) tcp_fin(t);
        else if (SEQ_GT(fseq, t->rcv_nxt)) { t->ooo_fin = 1; t->ooo_fin_seq = fseq; t->ack_now = 1; }
    }
    if (t->ooo_fin && t->ooo_fin_seq == t->rcv_nxt && !t->fin_rcvd) { t->ooo_fin = 0; tcp_fin(t); }
    if (t->state == TCP_TIME_WAIT) {
        if (t->ack_now) tcp_xmit(t, t->snd_nxt, 0, TH_ACK);
        goto drop;
    }
    tcp_output(t);
drop:
    pkt_free(p);
    return;
bad:
    net_ctr.tcp_bad++;
    pkt_free(p);
}

void tcp_error(ip4_t src, uint16_t sport, ip4_t dst, uint16_t dport, int err, int hard) {
    struct tcb *t = tcb_lookup(src, sport, dst, dport);
    if (!t) return;
    if (t->state == TCP_SYN_SENT && hard) {
        tcp_drop(t, err);
        return;
    }
    t->soft_error = err;                       /* reported if the connection times out */
}

/* ---- the socket side ----------------------------------------------------------------------- */

int tcp_sendable_state(const struct tcb *t) {
    return t->state == TCP_ESTABLISHED || t->state == TCP_CLOSE_WAIT;
}

uint32_t tcp_send_space(struct tcb *t) {
    uint32_t size = t->sk && t->sk->sndbuf ? t->sk->sndbuf : TCP_DEFAULT_BUF;
    if (size > 4 * TCP_DEFAULT_BUF) size = 4 * TCP_DEFAULT_BUF;
    if (!t->sndbuf.buf) return size;
    return ring_space(&t->sndbuf);
}

int tcp_append(struct tcb *t, struct uio *u, uint32_t n) {
    if (!t->sndbuf.buf) {
        uint32_t size = t->sk && t->sk->sndbuf ? t->sk->sndbuf : TCP_DEFAULT_BUF;
        if (size > 4 * TCP_DEFAULT_BUF) size = 4 * TCP_DEFAULT_BUF;
        if (size < 4096) size = 4096;
        int r = ring_alloc(&t->sndbuf, size);
        if (r < 0) return r;
    }
    n = MIN(n, ring_space(&t->sndbuf));
    if (ring_get_uio(&t->sndbuf, t->sndbuf.len, u, n) < 0) return -E_FAULT;
    t->sndbuf.len += n;
    return (int)n;
}

uint32_t tcp_readable(struct tcb *t) { return t->rcvbuf.len; }

int tcp_read(struct tcb *t, struct uio *u, uint32_t n, int peek) {
    n = MIN(n, t->rcvbuf.len);
    if (ring_put_uio(&t->rcvbuf, 0, u, n) < 0) return -E_FAULT;
    if (peek || !n) return (int)n;
    /* Out-of-order bytes live beyond len: consuming moves head, which keeps their offsets
     * relative to rcv_nxt valid. */
    ring_consume(&t->rcvbuf, n);
    /* Window update if the right edge moved by 2 segments or half the buffer. */
    if (t->state == TCP_ESTABLISHED || t->state == TCP_FIN_WAIT_1 || t->state == TCP_FIN_WAIT_2) {
        uint32_t newright = t->rcv_nxt + rcv_window(t);
        uint32_t grow = SEQ_GT(newright, t->rcv_adv) ? newright - t->rcv_adv : 0;
        if (grow >= 2 * t->rcv_mss || grow >= t->rcvbuf_size / 2) {
            t->ack_now = 1;
            tcp_output(t);
        }
    }
    return (int)n;
}

static void queue_fin(struct tcb *t) {
    if (t->fin_queued) return;
    t->fin_queued = 1;
    t->fin_seq = t->snd_buf_seq + t->sndbuf.len;
}

int tcp_shutdown(struct tcb *t, int how) {
    if (how == 0 || how == 2) {
        if (t->sk) t->sk->shut_rd = 1;
    }
    if (how == 1 || how == 2) {
        switch (t->state) {
        case TCP_ESTABLISHED: queue_fin(t); tcp_set_state(t, TCP_FIN_WAIT_1); tcp_output(t); break;
        case TCP_CLOSE_WAIT: queue_fin(t); tcp_set_state(t, TCP_LAST_ACK); tcp_output(t); break;
        case TCP_SYN_SENT: tcp_drop(t, 0); break;
        case TCP_SYN_RCVD: queue_fin(t); tcp_set_state(t, TCP_FIN_WAIT_1); break;
        default: break;
        }
        if (t->sk) t->sk->shut_wr = 1;
    }
    return 0;
}

/* The listener is closing: reset every connection it has not handed out. */
static void listener_close(struct tcb *l) {
    struct tcb *c;
    while ((c = l->synq) || (c = l->acceptq)) {
        tcp_xmit(c, c->snd_nxt, 0, TH_RST);
        tcp_drop(c, 0);
    }
}

void tcp_close(struct tcb *t, int abortive) {
    struct sock *sk = t->sk;
    t->sk = NULL;
    if (sk) sk->tcb = NULL;
    if (t->state == TCP_LISTEN) {
        listener_close(t);
        tcp_destroy(t);
        return;
    }
    if (t->state == TCP_CLOSED || t->state == TCP_SYN_SENT) {
        tcp_destroy(t);
        return;
    }
    if (t->state == TCP_TIME_WAIT) {
        ring_free(&t->sndbuf);
        ring_free(&t->rcvbuf);
        return;
    }
    /* Unread data, SO_LINGER with a zero timeout, or too many orphans: abort with RST
     * (RFC 2525 2.17); otherwise the normal FIN handshake continues without the socket. */
    if (abortive || t->rcvbuf.len || norphan >= TCP_ORPHAN_MAX) {
        tcp_xmit(t, t->snd_nxt, 0, TH_RST);
        tcp_destroy(t);
        return;
    }
    norphan++;
    t->orphan = 1;
    switch (t->state) {
    case TCP_SYN_RCVD: case TCP_ESTABLISHED:
        queue_fin(t); tcp_set_state(t, TCP_FIN_WAIT_1); tcp_output(t); break;
    case TCP_CLOSE_WAIT:
        queue_fin(t); tcp_set_state(t, TCP_LAST_ACK); tcp_output(t); break;
    case TCP_FIN_WAIT_2:
        t->t_finwait2 = net_now_ms() + TCP_FINWAIT2_MS; break;
    default: break;
    }
    ring_free(&t->rcvbuf);          /* nobody will read; further data gets a RST */
    if (t->state == TCP_CLOSED) tcp_destroy(t);
}

struct tcb *tcp_accept(struct tcb *l) {
    struct tcb *c = l->acceptq;
    if (!c) return NULL;
    l->acceptq = c->qnext;
    l->naccept--;
    c->qnext = NULL;
    c->parent = NULL;
    c->inq = 0;
    return c;
}

/* Readiness, following Linux's tcp_poll(): a connection that is over (reset, timed out,
 * closed) is readable (read returns 0 or the error), writable (write fails at once) and
 * hung up; a never-connected socket is writable and hung up. */
int tcp_poll(struct tcb *t) {
    enum { IN = 0x001, OUT = 0x004, ERR = 0x008, HUP = 0x010, RDNORM = 0x040, WRNORM = 0x100 };
    if (t->state == TCP_LISTEN) return t->acceptq ? IN | RDNORM : 0;
    int ev = 0;
    int over = t->state == TCP_CLOSED && (t->was_established || t->error);
    int rcv_shut = t->fin_rcvd || over || (t->sk && t->sk->shut_rd);
    int snd_shut = over || (t->sk && t->sk->shut_wr);
    if (t->error) ev |= ERR;
    if (t->state == TCP_CLOSED || (rcv_shut && snd_shut)) ev |= HUP;
    if (rcv_shut) ev |= IN | RDNORM;
    if (t->state != TCP_SYN_SENT && t->state != TCP_SYN_RCVD) {
        if (t->rcvbuf.len) ev |= IN | RDNORM;
        if (snd_shut || !tcp_sendable_state(t)) ev |= OUT | WRNORM;
        else {
            uint32_t sp = tcp_send_space(t), size = t->sndbuf.size ? t->sndbuf.size : sp;
            if (sp >= size / 2 || sp >= 16384) ev |= OUT | WRNORM;
        }
    }
    return ev;
}

/* netstat lines */
void tcp_dump(void (*line)(void *ctx, const char *fmt, ...), void *ctx) {
    char a[16], b[16];
    for (struct tcb *t = all_tcbs; t; t = t->gnext) {
        if (t->state == TCP_CLOSED && !t->bound) continue;
        line(ctx, "tcp %s:%u %s:%u %s %u %u %d\n", ip4_str(t->laddr, a), t->lport,
             ip4_str(t->raddr, b), t->rport, tcp_state_names[t->state], t->rcvbuf.len,
             t->sndbuf.len, t->sk ? sock_owner_pid(t->sk) : 0);
    }
}
