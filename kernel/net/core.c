/* Network core: packet buffers, checksums, the interface list, the loopback interface, the
 * network thread "netd" and its tick hook, start-up (driver probing). See <kernel/net.h> for
 * the concurrency rules and docs/network.md for the picture.
 *
 * Why a thread (and not protocol processing in the interrupt handler)? TCP input does a lot:
 * it copies data into socket buffers, sends ACKs, allocates connections, wakes processes.
 * Done in an interrupt handler, every socket system call would have to disable interrupts
 * around every touch of the shared state, including while copying to user memory (which can
 * page-fault). With one thread, all of that is ordinary process-context code that the
 * non-preemptive kernel already serialises; the interrupt handler shrinks to "ack the device,
 * wake netd", exactly like Linux's NAPI. The price: a context switch per batch of packets and,
 * when a CPU-bound user process is running, up to one scheduler time slice of latency. */
#include <kernel/net.h>
#include <kernel/io.h>
#include <kernel/mm.h>
#include <kernel/pci.h>
#include <kernel/printk.h>
#include <kernel/proc.h>
#include <kernel/sched.h>
#include <kernel/string.h>
#include <kernel/timer.h>

struct net_counters net_ctr;

/* ---- small helpers ------------------------------------------------------------------ */

char *ip4_str(ip4_t a, char *buf) {
    ksnprintf(buf, 16, "%u.%u.%u.%u", a >> 24, (a >> 16) & 255, (a >> 8) & 255, a & 255);
    return buf;
}

uint64_t net_now_ms(void) { return timer_ns() / 1000000ull; }

static uint64_t rng_state;
/* splitmix64, seeded from the TSC at boot and stirred with the TSC on every call: good
 * enough to make ports, IP ids and (with the keyed hash in tcp.c) ISNs unpredictable to an
 * off-path attacker in a teaching system; not a CSPRNG. */
uint64_t net_random(void) {
    rng_state += 0x9e3779b97f4a7c15ull ^ (rdtsc() << 7);
    uint64_t z = rng_state;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}

/* ---- checksums (RFC 1071) ------------------------------------------------------------ */

uint32_t csum_partial(const void *data, uint32_t len, uint32_t sum0) {
    const uint8_t *p = data;
    uint64_t sum = sum0;
    while (len >= 8) {
        uint64_t w;
        memcpy(&w, p, 8);
        /* Add the four big-endian 16-bit words of w (byte-swapped in the end). */
        sum += (w & 0xffffffff) + (w >> 32);
        p += 8;
        len -= 8;
    }
    while (len >= 2) {
        uint16_t w;
        memcpy(&w, p, 2);
        sum += w;
        p += 2;
        len -= 2;
    }
    if (len) sum += *p;                     /* odd byte: low byte in little-endian order */
    while (sum >> 32) sum = (sum & 0xffffffff) + (sum >> 32);
    return (uint32_t)sum;
}

/* The sum above is computed on little-endian words; the one's complement sum is byte-order
 * independent (RFC 1071 section 2(B)), so folding and storing the result with memcpy gives
 * the right bytes on the wire. csum_fold returns the value to store as-is (memcpy/raw). */
uint16_t csum_fold(uint32_t sum) {
    uint64_t s = sum;
    while (s >> 16) s = (s & 0xffff) + (s >> 16);
    return (uint16_t)~s;
}

uint32_t csum_pseudo(ip4_t src, ip4_t dst, uint8_t proto, uint32_t len) {
    uint8_t ph[12];
    put32(ph, src);
    put32(ph + 4, dst);
    ph[8] = 0;
    ph[9] = proto;
    put16(ph + 10, (uint16_t)len);
    return csum_partial(ph, 12, 0);
}

/* ---- packet buffers ------------------------------------------------------------------ */

static int pkts_live;
static uint32_t pkt_bytes;

int net_pkt_live(void) { return pkts_live; }
uint32_t net_pkt_bytes_live(void) { return pkt_bytes; }

struct pkt *pkt_alloc(uint32_t len) {
    if (len > 70000) return NULL;
    uint32_t size = PKT_HEADROOM + len;
    if (pkts_live >= NET_PKT_MAX || pkt_bytes + size > NET_PKT_BYTES_MAX) {
        net_ctr.pkt_alloc_fail++;
        return NULL;
    }
    struct pkt *p = kmalloc(sizeof *p + size);
    if (!p) { net_ctr.pkt_alloc_fail++; return NULL; }
    memset(p, 0, sizeof *p);
    p->size = size;
    p->data = p->buf + PKT_HEADROOM;
    p->len = 0;
    pkts_live++;
    pkt_bytes += size;
    return p;
}

void pkt_free(struct pkt *p) {
    if (!p) return;
    pkts_live--;
    pkt_bytes -= p->size;
    kfree(p);
}

uint8_t *pkt_push(struct pkt *p, uint32_t n) {
    if ((uint32_t)(p->data - p->buf) < n) return NULL;
    p->data -= n;
    p->len += n;
    return p->data;
}

uint8_t *pkt_put(struct pkt *p, uint32_t n) {
    uint32_t used = (uint32_t)(p->data - p->buf) + p->len;
    if (used + n > p->size) return NULL;
    uint8_t *r = p->data + p->len;
    p->len += n;
    return r;
}

void pkt_pull(struct pkt *p, uint32_t n) {
    if (n > p->len) n = p->len;
    p->data += n;
    p->len -= n;
}

void pkt_trim(struct pkt *p, uint32_t len) { if (len < p->len) p->len = len; }

struct pkt *pkt_copy(const uint8_t *data, uint32_t len) {
    struct pkt *p = pkt_alloc(len);
    if (!p) return NULL;
    memcpy(pkt_put(p, len), data, len);
    return p;
}

struct pkt *pkt_clone(const struct pkt *src) {
    struct pkt *p = pkt_copy(src->data, src->len);
    if (!p) return NULL;
    p->dev = src->dev;
    p->src = src->src;
    p->dst = src->dst;
    p->sport = src->sport;
    p->dport = src->dport;
    p->stamp_ms = src->stamp_ms;
    return p;
}

void pktq_push(struct pktq *q, struct pkt *p) {
    p->next = NULL;
    if (q->tail) q->tail->next = p; else q->head = p;
    q->tail = p;
    q->count++;
    q->bytes += p->len;
}

struct pkt *pktq_pop(struct pktq *q) {
    struct pkt *p = q->head;
    if (!p) return NULL;
    q->head = p->next;
    if (!q->head) q->tail = NULL;
    q->count--;
    q->bytes -= p->len;
    p->next = NULL;
    return p;
}

void pktq_purge(struct pktq *q) {
    struct pkt *p;
    while ((p = pktq_pop(q))) pkt_free(p);
}

/* ---- interfaces ---------------------------------------------------------------------- */

static struct netif *ifs[NETIF_MAX];
static int nifs;

int netif_register(struct netif *nif, const char *prefix) {
    if (nifs >= NETIF_MAX) return -1;
    int n = 0;
    for (int i = 0; i < nifs; i++)
        if (!strncmp(ifs[i]->name, prefix, strlen(prefix))) n++;
    ksnprintf(nif->name, sizeof nif->name, "%s%d", prefix, n);
    if (nif->is_loopback) strlcpy(nif->name, prefix, sizeof nif->name);
    nif->index = nifs + 1;
    if (!nif->irq_mode) nif->irq_mode = "-";
    ifs[nifs++] = nif;
    return 0;
}

struct netif *netif_get(int i) { return i >= 0 && i < nifs ? ifs[i] : NULL; }
struct netif *netif_by_name(const char *name) {
    for (int i = 0; i < nifs; i++) if (!strncmp(ifs[i]->name, name, sizeof ifs[i]->name)) return ifs[i];
    return NULL;
}
struct netif *netif_by_index(int index) { return index >= 1 && index <= nifs ? ifs[index - 1] : NULL; }

void netif_rx(struct netif *nif, struct pkt *p) {
    p->dev = nif;
    nif->st.rx_packets++;
    nif->st.rx_bytes += p->len;
    if (!(nif->flags & IFF_UP)) { nif->st.rx_dropped++; pkt_free(p); return; }
    if (nif->is_loopback) ip_input(nif, p);
    else ether_input(nif, p);
}

int netif_set_addr(struct netif *nif, ip4_t addr, ip4_t mask) {
    if (nif->addr && nif->netmask) route_del(nif->addr & nif->netmask, nif->netmask, 0, nif);
    if (nif->addr != addr) arp_flush_netif(nif);
    nif->addr = addr;
    nif->netmask = mask;
    nif->broadcast = addr ? (addr & mask) | ~mask : 0;
    if (addr && (nif->flags & IFF_UP)) {
        route_add(addr & mask, mask, 0, nif, RTF_UP, 0);
        if (!nif->is_loopback) arp_announce(nif);
    }
    return 0;
}

void netif_set_flags(struct netif *nif, uint32_t flags) {
    uint32_t keep = IFF_LOOPBACK | IFF_BROADCAST | IFF_MULTICAST | IFF_RUNNING | IFF_LOWER_UP;
    uint32_t old = nif->flags;
    nif->flags = (old & keep) | (flags & ~keep);
    if ((old ^ nif->flags) & (IFF_PROMISC | IFF_ALLMULTI)) {
        if (nif->ops && nif->ops->set_rx_mode) nif->ops->set_rx_mode(nif);
        kprintf("net: %s: promiscuous mode %s\n", nif->name, nif->flags & IFF_PROMISC ? "on" : "off");
    }
    if ((old & IFF_UP) && !(nif->flags & IFF_UP)) {
        route_del_netif(nif);
        arp_flush_netif(nif);
    } else if (!(old & IFF_UP) && (nif->flags & IFF_UP) && nif->addr) {
        route_add(nif->addr & nif->netmask, nif->netmask, 0, nif, RTF_UP, 0);
        if (!nif->is_loopback) arp_announce(nif);
    }
}

/* ---- loopback ---------------------------------------------------------------------------
 * lo carries IP packets without a link header. xmit only queues the packet; netd delivers it
 * on its next round, so sending never recurses into the receive path (a TCP ACK sent while
 * processing a segment on lo would otherwise re-enter tcp_input). */
#define LO_MTU 16384
#define LO_QUEUE_MAX 1024
static struct netif lo_if;
static struct pktq lo_queue;

static int lo_xmit(struct netif *nif, struct pkt *p) {
    if (lo_queue.count >= LO_QUEUE_MAX) {
        nif->st.tx_dropped++;
        pkt_free(p);
        return -105;    /* ENOBUFS */
    }
    nif->st.tx_packets++;
    nif->st.tx_bytes += p->len;
    pktq_push(&lo_queue, p);
    net_kick();
    return 0;
}
static int lo_poll(struct netif *nif, int budget) {
    int n = 0;
    struct pkt *p;
    while (n < budget && (p = pktq_pop(&lo_queue))) {
        netif_rx(nif, p);
        n++;
    }
    return n;
}
static int lo_pending(struct netif *nif) { (void)nif; return lo_queue.head != NULL; }
static int lo_link(struct netif *nif) { (void)nif; return 1; }
static const struct netif_ops lo_ops = {
    .xmit = lo_xmit, .poll = lo_poll, .rx_pending = lo_pending, .link_up = lo_link,
};
struct netif *netif_loopback(void) { return &lo_if; }

/* ---- netd ------------------------------------------------------------------------------- */

static volatile int net_work;          /* set by IRQs / tick / senders, cleared by netd */
static struct wait_queue net_wq;
static int netd_pid;
static int irq_pref = NET_IRQ_AUTO;
static volatile uint64_t ticks;
static volatile int timer_due;
static uint64_t next_link_check;

int net_irq_pref(void) { return irq_pref; }

void net_kick(void) {
    net_work = 1;
    wq_wake_one(&net_wq);
}

void net_use_polling(struct netif *nif) {
    nif->polled = 1;
    nif->irq_mode = "poll";
}

/* Timer interrupt, TIMER_HZ times a second. Must be quick: one look at each polled card's
 * descriptor ring, and a timer round every 10 ms. */
static void net_tick(void) {
    ticks++;
    int wake = 0;
    if (ticks % 10 == 0) { timer_due = 1; wake = 1; }
    for (int i = 0; i < nifs; i++) {
        struct netif *n = ifs[i];
        if (n->polled && n->ops->rx_pending && n->ops->rx_pending(n)) wake = 1;
    }
    if (wake && netd_pid > 0) net_kick();
}

static void check_links(uint64_t now) {
    if (now < next_link_check) return;
    next_link_check = now + 250;
    for (int i = 0; i < nifs; i++) {
        struct netif *n = ifs[i];
        if (n->is_loopback || !n->ops->link_up) continue;
        int up = n->ops->link_up(n) != 0;
        if (up == n->link) continue;
        n->link = up;
        if (up) n->flags |= IFF_RUNNING | IFF_LOWER_UP;
        else n->flags &= ~(uint32_t)(IFF_RUNNING | IFF_LOWER_UP);
        kprintf("net: %s: link %s\n", n->name, up ? "up" : "down");
        if (up && n->addr && (n->flags & IFF_UP)) arp_announce(n);
    }
}

/* One round: receive on every interface (bounded), timers when due. Returns nonzero if
 * there is more receive work. */
static int net_round(void) {
    int more = 0;
    for (int i = 0; i < nifs; i++) {
        struct netif *n = ifs[i];
        if (!n->ops->poll) continue;
        int got = n->ops->poll(n, 64);
        if (got >= 64) more = 1;
        else if (n->ops->irq_enable && !n->polled) n->ops->irq_enable(n);
    }
    if (timer_due) {
        timer_due = 0;
        uint64_t now = net_now_ms();
        check_links(now);
        arp_timer(now);
        ip_timer(now);
        tcp_timer(now);
    }
    return more;
}

static void netd_main(void *arg) {
    (void)arg;
    for (;;) {
        uint64_t f = irq_save();
        while (!net_work) wq_sleep(&net_wq, 0);
        net_work = 0;
        irq_restore(f);
        int rounds = 0;
        while (net_round()) {
            /* A flood: let user processes run between batches (non-preemptive kernel). */
            if (++rounds % 8 == 0) sched_yield_cpu();
        }
        if (lo_queue.head) net_work = 1;
    }
}

void net_start(void) {
    if (netd_pid || !proc_current()) return;
    netd_pid = kthread_create("netd", netd_main, 0, 0);
    if (netd_pid < 0) {
        kprintf("net: cannot start netd (%d)\n", netd_pid);
        netd_pid = 0;
        return;
    }
    kprintf("net: netd started (pid %d)\n", netd_pid);
    net_kick();
}

/* ---- start-up ----------------------------------------------------------------------------- */

/* "net=..." on the kernel command line. */
static void parse_cmdline(const char *c) {
    for (const char *s = c; s && *s; s++) {
        if ((s == c || s[-1] == ' ') && !strncmp(s, "net=", 4)) {
            const char *v = s + 4;
            if (!strncmp(v, "poll", 4)) irq_pref = NET_IRQ_POLL;
            else if (!strncmp(v, "intx", 4)) irq_pref = NET_IRQ_INTX;
            else if (!strncmp(v, "msi", 3)) irq_pref = NET_IRQ_MSI;
            else if (!strncmp(v, "off", 3)) irq_pref = NET_OFF;
        }
    }
}

/* Drivers (kernel/drivers/net/). */
int e1000_probe_all(void);
int virtio_net_probe_all(void);
void nic_report_unsupported(void);

void net_init(const struct boot_info *bi) {
    rng_state = rdtsc() ^ 0x6a09e667f3bcc908ull;
    parse_cmdline(bi && bi->cmdline ? bi->cmdline : "");

    lo_if.is_loopback = 1;
    lo_if.mtu = LO_MTU;
    lo_if.flags = IFF_UP | IFF_LOOPBACK | IFF_RUNNING | IFF_LOWER_UP;
    lo_if.ops = &lo_ops;
    lo_if.driver = "loopback";
    lo_if.irq_mode = "-";
    lo_if.link = 1;
    netif_register(&lo_if, "lo");
    netif_set_addr(&lo_if, IP4(127, 0, 0, 1), IP4(255, 0, 0, 0));

    if (irq_pref == NET_OFF) {
        kprintf("net: network drivers disabled (net=off)\n");
    } else {
        int n = e1000_probe_all();
        n += virtio_net_probe_all();
        nic_report_unsupported();
        if (n == 0) kprintf("net: no supported network card found; only lo is available\n");
    }
    for (int i = 0; i < nifs; i++) {
        struct netif *nf = ifs[i];
        if (nf->is_loopback) continue;
        nf->link = nf->ops->link_up ? nf->ops->link_up(nf) != 0 : 1;
        if (nf->link) nf->flags |= IFF_RUNNING | IFF_LOWER_UP;
        kprintf("net: %s: %s, MAC %02x:%02x:%02x:%02x:%02x:%02x, MTU %u, interrupts: %s, link %s\n",
                nf->name, nf->driver, nf->mac[0], nf->mac[1], nf->mac[2], nf->mac[3], nf->mac[4],
                nf->mac[5], nf->mtu, nf->irq_mode, nf->link ? "up" : "down");
    }
    if (sched_tick_hook_register(net_tick) < 0) kprintf("net: WARNING: no tick hook slot\n");
}
