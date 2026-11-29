/* Private to kernel/net/: byte rings, scatter/gather user buffers, the TCP control block.
 * Owned by NETWORK. */
#ifndef KERNEL_NET_INTERNAL_H
#define KERNEL_NET_INTERNAL_H
#include <kernel/net.h>
#include <kernel/file.h>

#define SOCK_STREAM 1
#define SOCK_DGRAM 2
#define SOCK_RAW 3

/* Linux errno values used by the stack (returned negated). */
#define E_PERM 1
#define E_INTR 4
#define E_BADF 9
#define E_AGAIN 11
#define E_NOMEM 12
#define E_ACCES 13
#define E_FAULT 14
#define E_INVAL 22
#define E_PIPE 32
#define E_NOPROTOOPT 92
#define E_PROTONOSUPPORT 93
#define E_SOCKTNOSUPPORT 94
#define E_OPNOTSUPP 95
#define E_AFNOSUPPORT 97
#define E_ADDRINUSE 98
#define E_ADDRNOTAVAIL 99
#define E_NETDOWN 100
#define E_NETUNREACH 101
#define E_CONNABORTED 103
#define E_CONNRESET 104
#define E_NOBUFS 105
#define E_ISCONN 106
#define E_NOTCONN 107
#define E_TIMEDOUT 110
#define E_CONNREFUSED 111
#define E_HOSTUNREACH 113
#define E_ALREADY 114
#define E_INPROGRESS 115
#define E_DESTADDRREQ 89
#define E_MSGSIZE 90
#define E_NOTSOCK 88

/* ---- a list of io_bufs (readv/sendmsg); a single read() uses one ------------------------ */
struct uio {
    struct io_buf *iov;
    int niov;
    int cur;
};
size_t uio_resid(const struct uio *u);
int uio_put(struct uio *u, const void *src, size_t n);    /* kernel -> caller; 0/-EFAULT */
int uio_get(struct uio *u, void *dst, size_t n);          /* caller -> kernel; 0/-EFAULT */
size_t uio_done(const struct uio *u);

/* ---- byte ring (TCP send and receive buffers) -------------------------------------------- */
struct ring {
    uint8_t *buf;
    uint32_t size, head, len;    /* data = [head, head+len) mod size */
};
int ring_alloc(struct ring *r, uint32_t size);            /* charges the socket buffer budget */
void ring_free(struct ring *r);
static inline uint32_t ring_space(const struct ring *r) { return r->size - r->len; }
/* Copy n bytes at offset off (from head) into the ring / out of it. off+n <= size. */
void ring_write_at(struct ring *r, uint32_t off, const void *src, uint32_t n);
void ring_read_at(const struct ring *r, uint32_t off, void *dst, uint32_t n);
int ring_put_uio(const struct ring *r, uint32_t off, struct uio *u, uint32_t n);  /* ring -> user */
int ring_get_uio(struct ring *r, uint32_t off, struct uio *u, uint32_t n);        /* user -> ring */
void ring_consume(struct ring *r, uint32_t n);

/* ---- TCP --------------------------------------------------------------------------------- */
enum tcp_state {
    TCP_CLOSED, TCP_LISTEN, TCP_SYN_SENT, TCP_SYN_RCVD, TCP_ESTABLISHED, TCP_FIN_WAIT_1,
    TCP_FIN_WAIT_2, TCP_CLOSE_WAIT, TCP_CLOSING, TCP_LAST_ACK, TCP_TIME_WAIT,
};
extern const char *const tcp_state_names[];

#define TCP_OOO_MAX 16              /* out-of-order ranges remembered */

struct tcb {
    struct tcb *hnext;              /* hash chain (connected) or listener list */
    struct tcb *gprev, *gnext;      /* list of all TCBs */
    struct sock *sk;                /* NULL: orphaned (closed by the user) or not yet accepted */
    struct tcb *parent;             /* listener, while in its SYN or accept queue */
    struct tcb *qnext;              /* SYN / accept queue link */
    int inq;                        /* 0, 1 = parent's SYN queue, 2 = parent's accept queue */
    int state;
    int hashed;
    ip4_t laddr, raddr;
    uint16_t lport, rport;

    /* send side */
    uint32_t iss, snd_una, snd_nxt, snd_max, snd_wnd, snd_wl1, snd_wl2, max_sndwnd;
    uint32_t snd_buf_seq;           /* sequence number of the first byte in sndbuf */
    uint32_t fin_seq;               /* valid when fin_queued */
    int fin_queued;                 /* shutdown(SHUT_WR)/close: FIN after the data */
    struct ring sndbuf;
    uint32_t mss;                   /* segment size we send */

    /* receive side */
    uint32_t irs, rcv_nxt, rcv_adv;
    struct ring rcvbuf;             /* [0,len) in order; out-of-order bytes stored beyond */
    struct { uint32_t start, end; } ooo[TCP_OOO_MAX];   /* sequence ranges beyond rcv_nxt */
    int nooo;
    int ooo_fin;                    /* FIN seen out of order at ooo_fin_seq */
    uint32_t ooo_fin_seq;
    int fin_rcvd;
    uint32_t rcv_mss;               /* MSS we advertised */
    uint32_t rcvbuf_size;
    uint32_t unacked_bytes;         /* received since our last ACK (delayed ACKs) */

    /* congestion control (Reno / NewReno, RFC 5681, RFC 6582) */
    uint32_t cwnd, ssthresh, recover;
    int dupacks, in_recovery;

    /* RTT (RFC 6298), milliseconds; srtt scaled by 8, rttvar by 4 */
    int32_t srtt8, rttvar4;
    uint32_t rto;
    int rtt_active;
    uint32_t rtt_seq;
    uint64_t rtt_start;
    int backoff;                    /* consecutive retransmission timeouts */
    int persist_backoff;

    /* timers: absolute net_now_ms(), 0 = off */
    uint64_t t_rexmt, t_persist, t_delack, t_2msl, t_finwait2;

    int ack_now;                    /* send an ACK at the next tcp_output */
    int nodelay;
    int syn_retries;
    int soft_error;                 /* from ICMP; reported if the connection times out */
    int error;                      /* hard error that closed the connection */
    int reset;                      /* closed by a RST from the peer */
    int was_established;
    int orphan;                     /* counted in the orphan limit (closed, not TIME_WAIT) */

    /* listener */
    int backlog, nsyn, naccept;
    struct tcb *synq, *acceptq;
    int reuseaddr;
    int bound;
};

struct tcb *tcp_tcb_new(struct sock *sk);
void tcp_attach(struct tcb *t, struct sock *sk);
/* bind/connect helpers; ports in host order */
int tcp_bind(struct tcb *t, ip4_t addr, uint16_t port, int reuse);
int tcp_listen(struct tcb *t, int backlog);
int tcp_connect(struct tcb *t, ip4_t dst, uint16_t port);
struct tcb *tcp_accept(struct tcb *listener);            /* next established child or NULL */
uint32_t tcp_send_space(struct tcb *t);
int tcp_append(struct tcb *t, struct uio *u, uint32_t n); /* into the send buffer */
void tcp_output(struct tcb *t);
uint32_t tcp_readable(struct tcb *t);
int tcp_read(struct tcb *t, struct uio *u, uint32_t n, int peek);
int tcp_shutdown(struct tcb *t, int how);
void tcp_close(struct tcb *t, int abortive);              /* the socket is going away */
int tcp_poll(struct tcb *t);
int tcp_sendable_state(const struct tcb *t);
int tcp_port_in_use(ip4_t addr, uint16_t port, int reuse);

int udp_output(struct sock *sk, struct pkt *p, ip4_t dst, uint16_t dport);
int raw_output(struct sock *sk, struct pkt *p, ip4_t dst);
void arp_dump(void (*line)(void *ctx, const char *fmt, ...), void *ctx);
#endif
