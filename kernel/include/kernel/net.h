/* Networking: the kernel-internal interface between the network drivers (kernel/drivers/net/),
 * the protocol stack (kernel/net/) and the socket layer. Owned by NETWORK. Design notes for
 * students: docs/network.md.
 *
 * CONCURRENCY (fits <kernel/proc.h> exactly):
 *  - All protocol processing (Ethernet, ARP, IPv4, ICMP, UDP, TCP, timers) runs in ONE kernel
 *    thread, "netd", or in system calls of processes. Both are process context on the one
 *    CPU and kernel code is not preempted, so the protocol state (interfaces, routes, ARP,
 *    sockets, TCBs, packet queues) needs no lock: whoever runs, runs to completion or to a
 *    sleep, and code never sleeps while that state is inconsistent.
 *  - Interrupt handlers and the timer tick hook do almost nothing: they acknowledge the
 *    device, set `net_work` and wake netd. The only data they share with process context is
 *    that flag and the device registers (irq_save where needed).
 *  - Received frames wait in the NIC's own receive ring until netd copies them out, so a
 *    burst that netd cannot keep up with is dropped by the hardware (counted as rx_dropped
 *    / missed), never by running out of kernel memory.
 *  - Memory is bounded everywhere: packet buffers (NET_PKT_MAX, NET_PKT_BYTES_MAX), socket
 *    buffers (NET_SOCKBUF_BYTES_MAX), ARP queues, reassembly, SYN queues, TIME_WAIT. */
#ifndef KERNEL_NET_H
#define KERNEL_NET_H
#include <stddef.h>
#include <stdint.h>
#include <bootinfo.h>
#include <kernel/sched.h>

struct file;
struct io_buf;
struct pci_device;

/* ---- byte order (x86 is little-endian; the wire is big-endian) -------------------------- */
static inline uint16_t ntohs16(uint16_t x) { return (uint16_t)((x << 8) | (x >> 8)); }
static inline uint32_t ntohl32(uint32_t x) { return __builtin_bswap32(x); }
#define htons16 ntohs16
#define htonl32 ntohl32
static inline uint16_t get16(const void *p) { const uint8_t *b = p; return (uint16_t)(b[0] << 8 | b[1]); }
static inline uint32_t get32(const void *p) {
    const uint8_t *b = p;
    return (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3];
}
static inline void put16(void *p, uint16_t v) { uint8_t *b = p; b[0] = (uint8_t)(v >> 8); b[1] = (uint8_t)v; }
static inline void put32(void *p, uint32_t v) {
    uint8_t *b = p;
    b[0] = (uint8_t)(v >> 24); b[1] = (uint8_t)(v >> 16); b[2] = (uint8_t)(v >> 8); b[3] = (uint8_t)v;
}

/* IPv4 addresses are kept in HOST byte order inside the stack (so masks and comparisons
 * are plain integer operations) and converted at the wire and at the sockaddr boundary. */
typedef uint32_t ip4_t;
#define IP4(a, b, c, d) ((ip4_t)(a) << 24 | (ip4_t)(b) << 16 | (ip4_t)(c) << 8 | (ip4_t)(d))
#define IP4_ANY 0u
#define IP4_BROADCAST 0xffffffffu
static inline int ip4_is_multicast(ip4_t a) { return (a >> 28) == 0xe; }
static inline int ip4_is_loopback(ip4_t a) { return (a >> 24) == 127; }
/* "a.b.c.d" into buf (>= 16 bytes); returns buf. */
char *ip4_str(ip4_t a, char *buf);

/* ---- packet buffers ------------------------------------------------------------------ */
#define PKT_HEADROOM 128            /* room for Ethernet + IP + TCP headers in front */
#define NET_PKT_MAX 4096            /* live packet buffers, system-wide */
#define NET_PKT_BYTES_MAX (16u << 20)

struct netif;
struct pkt {
    struct pkt *next;               /* queue link (owner's queue: ARP, socket, loopback) */
    struct netif *dev;              /* receiving interface */
    uint8_t *data;                  /* first valid byte */
    uint32_t len;                   /* valid bytes */
    uint32_t size;                  /* bytes in buf[] */
    /* metadata, filled by whoever needs it */
    ip4_t src, dst;                 /* UDP/raw receive queues: sender; ARP queue: next hop */
    uint16_t sport, dport;
    uint64_t stamp_ms;
    uint8_t buf[];
};
/* A buffer for `len` bytes of payload behind PKT_HEADROOM bytes of headroom; data/len set
 * to an empty payload area (len 0). NULL when the global limits are reached. */
struct pkt *pkt_alloc(uint32_t len);
void pkt_free(struct pkt *p);                    /* NULL ok */
uint8_t *pkt_push(struct pkt *p, uint32_t n);    /* prepend n bytes (header); NULL if no room */
uint8_t *pkt_put(struct pkt *p, uint32_t n);     /* append n bytes; NULL if no room */
void pkt_pull(struct pkt *p, uint32_t n);        /* drop n bytes from the front */
void pkt_trim(struct pkt *p, uint32_t len);      /* keep the first len bytes */
struct pkt *pkt_copy(const uint8_t *data, uint32_t len);
struct pkt *pkt_clone(const struct pkt *p);

struct pktq { struct pkt *head, *tail; uint32_t count, bytes; };
void pktq_push(struct pktq *q, struct pkt *p);
struct pkt *pktq_pop(struct pktq *q);
void pktq_purge(struct pktq *q);

/* Internet checksum (RFC 1071): one's complement sum. csum_partial accumulates 32 bits. */
uint32_t csum_partial(const void *data, uint32_t len, uint32_t sum);
uint16_t csum_fold(uint32_t sum);
uint32_t csum_pseudo(ip4_t src, ip4_t dst, uint8_t proto, uint32_t len);

/* ---- interfaces ---------------------------------------------------------------------- */
#define NETIF_MAX 8
#define IFF_UP 0x1
#define IFF_BROADCAST 0x2
#define IFF_LOOPBACK 0x8
#define IFF_RUNNING 0x40
#define IFF_NOARP 0x80
#define IFF_PROMISC 0x100
#define IFF_ALLMULTI 0x200
#define IFF_MULTICAST 0x1000
#define IFF_LOWER_UP 0x10000

struct netif_stats {
    uint64_t rx_packets, rx_bytes, rx_errors, rx_dropped, rx_multicast;
    uint64_t tx_packets, tx_bytes, tx_errors, tx_dropped;
};

struct netif_ops {
    /* Send one Ethernet frame (p->data .. p->len, without FCS). Always consumes p.
     * Returns 0 or -errno (the frame is dropped and counted either way). */
    int (*xmit)(struct netif *nif, struct pkt *p);
    /* Move up to `budget` received frames to the stack with netif_rx(); returns how many. */
    int (*poll)(struct netif *nif, int budget);
    /* Interrupt/tick context: nonzero if poll() has work (cheap: descriptor status bits). */
    int (*rx_pending)(struct netif *nif);
    /* After netd polled: re-enable the device's interrupts (NULL: none). */
    void (*irq_enable)(struct netif *nif);
    /* Apply IFF_PROMISC / IFF_ALLMULTI and the multicast filter. */
    void (*set_rx_mode)(struct netif *nif);
    /* Current carrier state (1 = link up). */
    int (*link_up)(struct netif *nif);
};

struct netif {
    char name[16];
    int index;                      /* 1.. (Linux ifindex style) */
    int is_loopback;
    uint8_t mac[6];
    uint32_t mtu;
    uint32_t flags;                 /* IFF_* */
    ip4_t addr, netmask, broadcast; /* 0 = unconfigured */
    struct netif_stats st;
    const struct netif_ops *ops;
    void *priv;
    const char *driver;             /* "e1000 (82540EM)" */
    const char *irq_mode;           /* "msi", "intx", "poll", "-" */
    int polled;                     /* 1: no interrupts, the tick hook polls rx_pending */
    int link;                       /* last carrier state seen by netd */
};

/* Register an interface (drivers call this from their probe); assigns name and index.
 * prefix "eth" -> eth0, eth1 ... */
int netif_register(struct netif *nif, const char *prefix);
struct netif *netif_get(int i);                  /* i-th registered, NULL past the end */
struct netif *netif_by_name(const char *name);
struct netif *netif_by_index(int index);
struct netif *netif_loopback(void);
/* Driver -> stack: one received frame (copied out of the DMA buffer by the caller). */
void netif_rx(struct netif *nif, struct pkt *p);
/* Driver -> netd: something happened (interrupt, link change). Safe from IRQ context. */
void net_kick(void);
/* Change address/netmask (updates the connected route, announces with gratuitous ARP). */
int netif_set_addr(struct netif *nif, ip4_t addr, ip4_t mask);
void netif_set_flags(struct netif *nif, uint32_t flags);

/* ---- the network thread, time, init ------------------------------------------------- */
/* Called once from kmain after PCI and the timer (and with interrupts on): probes the
 * network cards, creates lo, registers the tick hook. */
void net_init(const struct boot_info *bi);
/* Start netd if it is not running yet (needs the scheduler: called from the first socket
 * system call; until then frames wait in the NIC rings). */
void net_start(void);
uint64_t net_now_ms(void);
/* Interrupt mode requested on the command line: "net=poll", "net=intx", "net=msi"
 * (default: best available), "net=off" (no network drivers at all). */
enum { NET_IRQ_AUTO, NET_IRQ_POLL, NET_IRQ_INTX, NET_IRQ_MSI, NET_OFF };
int net_irq_pref(void);
/* Drivers: the device has no usable interrupt; netd polls it from the tick. */
void net_use_polling(struct netif *nif);
/* Random numbers for ISNs, IP ids, ephemeral ports (TSC-seeded; not cryptographic). */
uint64_t net_random(void);

/* ---- link layer: Ethernet II and ARP (kernel/net/arp.c) -------------------------------- */
#define ETH_HLEN 14
#define ETH_P_IP 0x0800
#define ETH_P_ARP 0x0806
void ether_input(struct netif *nif, struct pkt *p);
/* Send an IP packet (p->data = IP header) to next hop `nh` on nif (resolving with ARP;
 * the packet may wait in the ARP queue). Consumes p. */
int ether_output_ip(struct netif *nif, ip4_t nh, struct pkt *p);
void arp_timer(uint64_t now);
void arp_announce(struct netif *nif);           /* gratuitous ARP for nif->addr */
void arp_flush_netif(struct netif *nif);
int arp_count(void);

/* ---- IPv4 (kernel/net/ip.c) ------------------------------------------------------------ */
#define IPPROTO_ICMP 1
#define IPPROTO_TCP 6
#define IPPROTO_UDP 17
#define IP_DEFAULT_TTL 64
#define IP_HLEN 20
void ip_input(struct netif *nif, struct pkt *p);
/* p->data = transport header + payload. Prepends the IP header, routes, sends.
 * src == 0: the outgoing interface's address. Always consumes p. 0 or -errno
 * (-ENETUNREACH no route, -EMSGSIZE larger than the MTU: no fragmentation on send). */
struct ip_opts { uint8_t ttl, tos; int df; int dontroute; int allow_bcast; };
int ip_output(struct pkt *p, ip4_t src, ip4_t dst, uint8_t proto, const struct ip_opts *o);
/* Is a one of this host's addresses (or 127/8)? */
int ip_is_local(ip4_t a);
/* Is a a broadcast address on some interface (255.255.255.255 or a subnet broadcast)? */
int ip_is_broadcast(ip4_t a);
void ip_timer(uint64_t now);                    /* reassembly timeouts */
int ip_reasm_count(void);

/* Routing table. dst/mask/gw in host order; gw 0 = directly connected. */
#define RTF_UP 0x1
#define RTF_GATEWAY 0x2
#define RTF_HOST 0x4
#define ROUTE_MAX 32
struct route {
    ip4_t dst, mask, gw;
    struct netif *nif;
    uint16_t flags;
    int16_t metric;
    int used;
};
int route_add(ip4_t dst, ip4_t mask, ip4_t gw, struct netif *nif, int flags, int metric);
int route_del(ip4_t dst, ip4_t mask, ip4_t gw, struct netif *nif);
void route_del_netif(struct netif *nif);
/* Look up dst: outgoing interface, next hop, preferred source. -ENETUNREACH if none. */
int route_lookup(ip4_t dst, struct netif **nif, ip4_t *nexthop, ip4_t *src);
const struct route *route_get(int i);

/* ---- ICMP (kernel/net/icmp.c) ------------------------------------------------------------ */
void icmp_input(struct netif *nif, struct pkt *p, ip4_t src, ip4_t dst, const uint8_t *iph);
/* Send an ICMP error about the received datagram `iph` (IP header + data, `len` bytes). */
void icmp_send_error(const uint8_t *iph, uint32_t len, uint8_t type, uint8_t code);
/* Report an error about a datagram we sent (ICMP from the network, or a local ARP failure)
 * to the transport protocol: iph = the original IP header + at least 8 bytes. */
void net_report_error(const uint8_t *iph, uint32_t len, int err, int hard);

/* ---- UDP and raw sockets (kernel/net/udp.c) ------------------------------------------------ */
void udp_input(struct netif *nif, struct pkt *p, ip4_t src, ip4_t dst, const uint8_t *iph,
               uint32_t iplen);
void udp_error(ip4_t src, uint16_t sport, ip4_t dst, uint16_t dport, int err);
/* Copy of an ICMP datagram (p->data = IP header) for the raw sockets. */
void raw_input(struct pkt *p, uint8_t proto, ip4_t src, ip4_t dst);

/* ---- TCP (kernel/net/tcp*.c) -------------------------------------------------------------- */
void tcp_input(struct netif *nif, struct pkt *p, ip4_t src, ip4_t dst);
void tcp_timer(uint64_t now);
void tcp_error(ip4_t src, uint16_t sport, ip4_t dst, uint16_t dport, int err, int hard);

/* ---- sockets (kernel/net/socket.c) ---------------------------------------------------------- */
#define NET_SOCKBUF_BYTES_MAX (48u << 20)        /* all socket buffers together */
struct tcb;
struct sock {
    struct sock *next;              /* all sockets (netstat) */
    int type, protocol;             /* SOCK_STREAM/DGRAM/RAW, IPPROTO_* */
    struct wait_queue wq;           /* readers, writers, connect, accept */
    int error;                      /* pending asynchronous error (SO_ERROR), positive errno */
    int owner_pid;
    /* options */
    int reuseaddr, broadcast, keepalive, dontroute, nodelay, syncnt;
    int linger_on, linger_s;
    uint64_t rcvtimeo_ms, sndtimeo_ms;  /* 0 = forever */
    uint32_t rcvbuf, sndbuf;
    uint8_t ttl, tos;
    /* addresses (UDP/raw; TCP keeps its own in the TCB too) */
    ip4_t laddr, raddr;
    uint16_t lport, rport;
    int bound, connected;
    int shut_rd, shut_wr;
    /* UDP/raw receive queue (datagrams; pkt->src/sport = sender) */
    struct pktq rxq;
    struct tcb *tcb;                /* SOCK_STREAM */
};
struct sock *sock_alloc(int type, int protocol);
void sock_wake(struct sock *sk);                 /* readers/writers + poll() */
int sock_count(void);
struct sock *sock_first(void);
int sock_owner_pid(const struct sock *sk);   /* a live process holding the socket, else 0 (netstat -p) */
/* Socket buffer memory accounting (ring buffers of TCP, datagram queues). */
int sockbuf_charge(uint32_t bytes);              /* 0, or -ENOBUFS over the global limit */
void sockbuf_uncharge(uint32_t bytes);
uint32_t sockbuf_used(void);
int sock_is_socket_file(struct file *f);
/* The SIOC* interface ioctls and k36_netinfo (kernel/net/netctl.c). */
int net_ioctl(unsigned long cmd, unsigned long arg);

/* ---- statistics (netstat -s, leak tests) ------------------------------------------------- */
struct net_counters {
    uint64_t ip_in, ip_out, ip_bad, ip_not_for_us, ip_frag_in, ip_reasm_ok, ip_reasm_fail,
             ip_reasm_timeout, ip_noroute, ip_toobig;
    uint64_t icmp_in, icmp_out, icmp_bad, icmp_ratelimited;
    uint64_t udp_in, udp_out, udp_noport, udp_bad, udp_rcvbuf_drop;
    uint64_t tcp_in, tcp_out, tcp_bad, tcp_rexmt, tcp_fast_rexmt, tcp_timeouts, tcp_rst_in,
             tcp_rst_out, tcp_active, tcp_passive, tcp_synq_drop, tcp_ooo, tcp_dup,
             tcp_challenge_ack, tcp_probes;
    uint64_t arp_in, arp_out, arp_fail, arp_queue_drop;
    uint64_t pkt_alloc_fail;
};
extern struct net_counters net_ctr;
int net_pkt_live(void);
uint32_t net_pkt_bytes_live(void);
int tcp_tcb_count(void);
int tcp_timewait_count(void);
int tcp_orphan_count(void);
/* One line per TCP connection for k36_netinfo(K36_NET_SOCKETS). */
struct text_sink;
void tcp_dump(void (*line)(void *ctx, const char *fmt, ...), void *ctx);
#endif
