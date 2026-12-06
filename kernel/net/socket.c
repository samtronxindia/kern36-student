/* The socket layer: socket objects as open file descriptions, and the BSD socket system calls
 * (Linux x86_64 numbers and structure layouts: socket 41 ... getsockopt 55, accept4 288).
 *
 * A socket is an ordinary `struct file` whose ops are sock_fops and whose priv is a
 * struct sock. So read/write/readv/writev/close/dup/fork/poll/fcntl(O_NONBLOCK)/FIONBIO all
 * work through the generic descriptor code of kernel/fs/, and the last close (file_put ->
 * release) closes the connection: FIN, or RST if unread data is left (RFC 2525).
 *
 * Blocking calls sleep on the socket's wait queue with the <kernel/sched.h> pattern and are
 * interrupted by signals (EINTR; Linux restarts some of them with SA_RESTART, kern36 never
 * does). SO_RCVTIMEO / SO_SNDTIMEO bound the sleeps (EAGAIN, and EINPROGRESS for connect). */
#include "net_internal.h"
#include <kernel/io.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/proc.h>
#include <kernel/proc_internal.h>
#include <kernel/fdtable.h>
#include <kernel/sched.h>
#include <kernel/string.h>
#include <kernel/syscall.h>
#include <kernel/timer.h>
#include <kernel/uaccess.h>
#include <kernel/uapi_io.h>

#define AF_UNSPEC 0
#define AF_UNIX 1
#define AF_INET 2
#define AF_INET6 10
#define SOCK_NONBLOCK 04000
#define SOCK_CLOEXEC 02000000
#define SOCK_TYPE_MASK 0xf

#define SOL_SOCKET 1
#define SO_REUSEADDR 2
#define SO_TYPE 3
#define SO_ERROR 4
#define SO_DONTROUTE 5
#define SO_BROADCAST 6
#define SO_SNDBUF 7
#define SO_RCVBUF 8
#define SO_KEEPALIVE 9
#define SO_OOBINLINE 10
#define SO_LINGER 13
#define SO_REUSEPORT 15
#define SO_RCVLOWAT 18
#define SO_SNDLOWAT 19
#define SO_RCVTIMEO 20
#define SO_SNDTIMEO 21
#define SO_ACCEPTCONN 30
#define SO_PROTOCOL 38
#define SO_DOMAIN 39
#define SOL_IP 0
#define IP_TOS 1
#define IP_TTL 2
#define IP_HDRINCL 3
#define SOL_TCP 6
#define TCP_NODELAY 1
#define TCP_MAXSEG 2
#define TCP_KEEPIDLE 4
#define TCP_KEEPINTVL 5
#define TCP_KEEPCNT 6
#define TCP_SYNCNT 7

#define MSG_OOB 0x1
#define MSG_PEEK 0x2
#define MSG_DONTROUTE 0x4
#define MSG_TRUNC 0x20
#define MSG_DONTWAIT 0x40
#define MSG_EOR 0x80
#define MSG_WAITALL 0x100
#define MSG_NOSIGNAL 0x4000
#define MSG_CMSG_CLOEXEC 0x40000000

#define DGRAM_MAX 65507                 /* 65535 - IP header - UDP header */
#define UDP_DEFAULT_RCVBUF (208u << 10)
#define TCP_DEFAULT_SOCKBUF 65536
#define SOCK_MAX 4096

static struct sock *socks;
static int nsocks;
static uint32_t sockbuf_bytes;

int sock_count(void) { return nsocks; }
struct sock *sock_first(void) { return socks; }
uint32_t sockbuf_used(void) { return sockbuf_bytes; }

int sockbuf_charge(uint32_t bytes) {
    if (sockbuf_bytes + bytes > NET_SOCKBUF_BYTES_MAX) return -E_NOBUFS;
    sockbuf_bytes += bytes;
    return 0;
}
void sockbuf_uncharge(uint32_t bytes) { sockbuf_bytes -= bytes; }

void sock_wake(struct sock *sk) {
    wq_wake_all(&sk->wq);
    io_poll_wake();
}

static void rxq_purge(struct sock *sk) {
    struct pkt *p;
    while ((p = pktq_pop(&sk->rxq))) { sockbuf_uncharge(p->size); pkt_free(p); }
}

struct sock *sock_alloc(int type, int protocol) {
    if (nsocks >= SOCK_MAX) return NULL;
    struct sock *sk = kzalloc(sizeof *sk);
    if (!sk) return NULL;
    sk->type = type;
    sk->protocol = protocol;
    sk->rcvbuf = type == SOCK_STREAM ? TCP_DEFAULT_SOCKBUF : UDP_DEFAULT_RCVBUF;
    sk->sndbuf = type == SOCK_STREAM ? TCP_DEFAULT_SOCKBUF : UDP_DEFAULT_RCVBUF;
    struct proc *cur = proc_current();
    sk->owner_pid = cur ? proc_tgid(cur) : 0;      /* the process, not the thread */
    sk->next = socks;
    socks = sk;
    nsocks++;
    return sk;
}

static void sock_free(struct sock *sk) {
    struct sock **pp = &socks;
    while (*pp && *pp != sk) pp = &(*pp)->next;
    if (*pp) *pp = sk->next;
    nsocks--;
    rxq_purge(sk);
    kfree(sk);
}

/* Take the pending asynchronous error (SO_ERROR semantics: reading clears it). */
static int take_error(struct sock *sk) {
    int e = sk->error;
    if (!e && sk->tcb && sk->tcb->error) { e = sk->tcb->error; sk->tcb->error = 0; }
    sk->error = 0;
    return e;
}

/* ---- file operations --------------------------------------------------------------------- */

static long do_send(struct file *f, struct sock *sk, struct uio *u, int flags, int has_addr,
                    ip4_t dst, uint16_t dport);
static long do_recv(struct file *f, struct sock *sk, struct uio *u, int flags, ip4_t *src,
                    uint16_t *sport, int *msg_flags);

static int64_t sock_read(struct file *f, struct io_buf *b, uint64_t *off) {
    (void)off;
    struct uio u = { b, 1, 0 };
    return do_recv(f, f->priv, &u, 0, NULL, NULL, NULL);
}
static int64_t sock_write(struct file *f, struct io_buf *b, uint64_t *off) {
    (void)off;
    struct uio u = { b, 1, 0 };
    return do_send(f, f->priv, &u, 0, 0, 0, 0);
}

static int sock_poll(struct file *f) {
    struct sock *sk = f->priv;
    if (sk->type == SOCK_STREAM) return sk->tcb ? tcp_poll(sk->tcb) : K_POLLHUP;
    int ev = K_POLLOUT | K_POLLWRNORM;
    if (sk->rxq.head || sk->shut_rd || sk->error) ev |= K_POLLIN | K_POLLRDNORM;
    if (sk->error) ev |= K_POLLERR;
    if (sk->shut_rd && sk->shut_wr) ev |= K_POLLHUP;
    return ev;
}

static int sock_stat(struct file *f, struct vfs_stat *st) {
    memset(st, 0, sizeof *st);
    st->mode = 0140000 | 0777;             /* S_IFSOCK */
    st->ino = (uint64_t)(uintptr_t)f->priv & 0xffffffff;
    st->nlink = 1;
    st->blksize = 4096;
    st->dev = 0xfd;                        /* "sockfs" */
    struct proc *cur = proc_current();
    const struct cred *c = proc_cred(cur);
    st->uid = c->euid;
    st->gid = c->egid;
    return 0;
}

static int sock_ioctl(struct file *f, unsigned long cmd, unsigned long arg) {
    struct sock *sk = f->priv;
    if (cmd == K_FIONREAD || cmd == 0x5411 /* TIOCOUTQ / SIOCOUTQ */) {
        int v = 0;
        if (cmd == K_FIONREAD) {
            if (sk->type == SOCK_STREAM) v = sk->tcb && sk->tcb->state != TCP_LISTEN ? (int)tcp_readable(sk->tcb) : 0;
            else v = sk->rxq.head ? (int)sk->rxq.head->len : 0;
        } else if (sk->type == SOCK_STREAM && sk->tcb) {
            v = (int)sk->tcb->sndbuf.len;
        }
        return copy_to_user((void *)arg, &v, sizeof v) < 0 ? -E_FAULT : 0;
    }
    return net_ioctl(cmd, arg);
}

static void sock_release(struct file *f) {
    struct sock *sk = f->priv;
    if (!sk) return;
    if (sk->tcb) tcp_close(sk->tcb, sk->linger_on && sk->linger_s == 0);
    sock_wake(sk);
    sock_free(sk);
}

static const struct file_ops sock_fops = {
    .name = "socket", .read = sock_read, .write = sock_write, .poll = sock_poll,
    .stat = sock_stat, .ioctl = sock_ioctl, .release = sock_release,
};

int sock_is_socket_file(struct file *f) { return f->ops == &sock_fops; }

/* netstat -p: the process that holds the socket now. The socket records only the process that
 * created it, but descriptors are inherited and passed on (a daemon forks and its parent
 * exits), so: the creator while it still holds a descriptor for the socket, else the first
 * live process (lowest slot) that does, else 0, which netstat prints as "-". Walks every
 * descriptor table, which is fine for a text dump a human asks for. Processes are looked at
 * through their leader (pids are process ids): it keeps the process's descriptor table, also
 * as a ZOMBIE anchor while other threads run after main ended; a zombie whose threads have
 * all ended holds nothing. */
static int holds_sock(struct proc *p, const struct sock *sk) {
    if (p != p->leader) return 0;               /* threads share the leader's descriptors */
    if (p->state == P_ZOMBIE && !p->nthreads) return 0;
    return io_proc_holds(proc_io_state(p), &sock_fops, sk);
}

int sock_owner_pid(const struct sock *sk) {
    struct proc *c = proc_by_pid(sk->owner_pid);
    if (c && holds_sock(c, sk)) return sk->owner_pid;
    for (int i = 0; i < NPROC; i++) {
        struct proc *p = proc_table[i];
        if (p && p->state != P_UNUSED && p->state != P_EMBRYO && p->state != P_DEAD && holds_sock(p, sk))
            return p->tgid;
    }
    return 0;
}

/* fd -> socket, with a reference on the file (file_put when done). */
static struct sock *sock_fd(int fd, struct file **fp, long *err) {
    struct file *f = fd_get(fd);
    if (!f) { *err = -E_BADF; return NULL; }
    if (f->ops != &sock_fops) { file_put(f); *err = -E_NOTSOCK; return NULL; }
    *fp = f;
    return f->priv;
}

/* ---- waiting ----------------------------------------------------------------------------- */

/* Sleep until cond(sk) is true. timeout_ms 0 = forever. 0, -EAGAIN (timeout) or -EINTR. */
static int sock_wait(struct sock *sk, int (*cond)(struct sock *), uint64_t timeout_ms) {
    uint64_t deadline = timeout_ms ? net_now_ms() + timeout_ms : 0;
    uint64_t fl = irq_save();
    while (!cond(sk)) {
        int r;
        if (deadline) {
            uint64_t now = net_now_ms();
            if (now >= deadline) { irq_restore(fl); return -E_AGAIN; }
            r = wq_sleep_timeout(&sk->wq, 1, deadline - now);
        } else {
            r = wq_sleep(&sk->wq, 1);
        }
        if (r == -E_INTR) { irq_restore(fl); return -E_INTR; }
    }
    irq_restore(fl);
    return 0;
}

static int is_nonblock(struct file *f, int flags) {
    return (f->flags & K_O_NONBLOCK) || (flags & MSG_DONTWAIT);
}

static void sigpipe(int flags) {
    if (flags & MSG_NOSIGNAL) return;
    signal_send_current(K_SIGPIPE);         /* the sending thread's (POSIX) */
}

/* ---- addresses ---------------------------------------------------------------------------- */

struct k_sockaddr_in { uint16_t family; uint16_t port; uint32_t addr; uint8_t zero[8]; };

static long get_addr(long uaddr, long len, ip4_t *a, uint16_t *port, int *family) {
    if (len < 2 || len > 128) return -E_INVAL;
    struct k_sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    if (copy_from_user(&sa, (const void *)uaddr, len < (long)sizeof sa ? (size_t)len : sizeof sa) < 0)
        return -E_FAULT;
    *family = sa.family;
    if (sa.family == AF_UNSPEC) return 0;
    if (sa.family != AF_INET) return -E_AFNOSUPPORT;
    if (len < (long)sizeof sa) return -E_INVAL;
    *a = ntohl32(sa.addr);
    *port = ntohs16(sa.port);
    return 0;
}

/* Linux: copy min(*ulen, 16) bytes, then store the real size (16) in *ulen. */
static long put_addr(long uaddr, long ulen, ip4_t a, uint16_t port) {
    if (!uaddr) return 0;
    uint32_t len;
    if (copy_from_user(&len, (const void *)ulen, sizeof len) < 0) return -E_FAULT;
    if ((int32_t)len < 0) return -E_INVAL;
    struct k_sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.family = AF_INET;
    sa.port = htons16(port);
    sa.addr = htonl32(a);
    uint32_t n = len < sizeof sa ? len : sizeof sa;
    if (n && copy_to_user((void *)uaddr, &sa, n) < 0) return -E_FAULT;
    len = sizeof sa;
    if (copy_to_user((void *)ulen, &len, sizeof len) < 0) return -E_FAULT;
    return 0;
}

static int addr_usable_locally(ip4_t a) {
    return a == IP4_ANY || ip_is_local(a) || ip_is_broadcast(a);
}

/* UDP port allocation and conflicts (TCP has its own in tcp.c). */
static int udp_port_in_use(struct sock *self, ip4_t addr, uint16_t port, int reuse) {
    for (struct sock *s = socks; s; s = s->next) {
        if (s == self || s->type != self->type || !s->bound || s->lport != port) continue;
        if (addr && s->laddr && addr != s->laddr) continue;
        if (reuse && s->reuseaddr) continue;
        return 1;
    }
    return 0;
}

static int udp_bind(struct sock *sk, ip4_t addr, uint16_t port) {
    if (port == 0) {
        uint32_t range = 65535 - 49152 + 1, start = (uint32_t)net_random() % range;
        for (uint32_t i = 0; i < range && !port; i++) {
            uint16_t p = (uint16_t)(49152 + (start + i) % range);
            if (!udp_port_in_use(sk, addr, p, 0)) port = p;
        }
        if (!port) return -E_ADDRINUSE;
    } else if (udp_port_in_use(sk, addr, port, sk->reuseaddr)) {
        return -E_ADDRINUSE;
    }
    sk->laddr = addr;
    sk->lport = port;
    sk->bound = 1;
    return 0;
}

/* ---- system calls ---------------------------------------------------------------------- */

static long install(struct sock *sk, int flags) {
    struct file *f = file_alloc(&sock_fops, K_O_RDWR | ((flags & SOCK_NONBLOCK) ? K_O_NONBLOCK : 0));
    if (!f) return -23;                                   /* ENFILE */
    f->priv = sk;
    int fd = fd_install(f, (flags & SOCK_CLOEXEC) != 0);
    if (fd < 0) file_put(f);                              /* releases the socket too */
    return fd;
}

long sys_socket(long domain, long type, long protocol, long a3, long a4, long a5) {
    (void)a3; (void)a4; (void)a5;
    net_start();
    int t = (int)type & SOCK_TYPE_MASK;
    int fl = (int)type & ~SOCK_TYPE_MASK;
    if (fl & ~(SOCK_NONBLOCK | SOCK_CLOEXEC)) return -E_INVAL;
    if (domain != AF_INET) return -E_AFNOSUPPORT;         /* no AF_UNIX, no IPv6 */
    int proto = (int)protocol;
    switch (t) {
    case SOCK_STREAM:
        if (proto && proto != IPPROTO_TCP) return -E_PROTONOSUPPORT;
        proto = IPPROTO_TCP;
        break;
    case SOCK_DGRAM:
        if (proto && proto != IPPROTO_UDP) return -E_PROTONOSUPPORT;
        proto = IPPROTO_UDP;
        break;
    case SOCK_RAW:
        if (!cred_is_root(cred_current())) return -E_PERM;   /* docs/security.md */
        if (proto != IPPROTO_ICMP) return -E_PROTONOSUPPORT;
        break;
    default:
        return -E_SOCKTNOSUPPORT;
    }
    struct sock *sk = sock_alloc(t, proto);
    if (!sk) return -E_NOBUFS;
    if (t == SOCK_STREAM) {
        struct tcb *tc = tcp_tcb_new(sk);
        if (!tc) { sock_free(sk); return -E_NOBUFS; }
        sk->tcb = tc;
    }
    if (t == SOCK_RAW) sk->bound = 1;
    long fd = install(sk, fl);
    return fd;
}

long sys_socketpair(long domain, long type, long protocol, long sv, long a4, long a5) {
    (void)type; (void)protocol; (void)sv; (void)a4; (void)a5;
    /* AF_UNIX is not implemented (pipes cover the usual uses). */
    return domain == AF_UNIX ? -E_OPNOTSUPP : -E_AFNOSUPPORT;
}

long sys_bind(long fd, long uaddr, long len, long a3, long a4, long a5) {
    (void)a3; (void)a4; (void)a5;
    struct file *f;
    long err = -E_BADF;
    struct sock *sk = sock_fd((int)fd, &f, &err);
    if (!sk) return err;
    ip4_t a = 0;
    uint16_t port = 0;
    int fam = 0;
    long r = get_addr(uaddr, len, &a, &port, &fam);
    if (r == 0 && fam != AF_INET) r = fam == AF_UNSPEC && a == 0 ? 0 : -E_AFNOSUPPORT;
    if (r == 0 && !addr_usable_locally(a)) r = -E_ADDRNOTAVAIL;
    /* Ports below 1024 are root's (docs/security.md). */
    if (r == 0 && port && port < 1024 && sk->type != SOCK_RAW && !cred_is_root(cred_current())) r = -E_ACCES;
    if (r == 0) {
        if (sk->type == SOCK_STREAM) {
            if (sk->tcb->bound || sk->tcb->state != TCP_CLOSED) r = -E_INVAL;
            else r = tcp_bind(sk->tcb, a, port, sk->reuseaddr);
            if (r == 0) { sk->laddr = a; sk->lport = sk->tcb->lport; sk->bound = 1; }
        } else if (sk->type == SOCK_DGRAM) {
            r = sk->bound ? -E_INVAL : udp_bind(sk, a, port);
        } else {
            sk->laddr = a;
        }
    }
    file_put(f);
    return r;
}

long sys_listen(long fd, long backlog, long a2, long a3, long a4, long a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    struct file *f;
    long err = -E_BADF;
    struct sock *sk = sock_fd((int)fd, &f, &err);
    if (!sk) return err;
    long r;
    if (sk->type != SOCK_STREAM) r = -E_OPNOTSUPP;
    else if (sk->tcb->state != TCP_CLOSED && sk->tcb->state != TCP_LISTEN) r = -E_INVAL;
    else {
        sk->tcb->reuseaddr = sk->reuseaddr;
        sk->tcb->nodelay = sk->nodelay;
        r = tcp_listen(sk->tcb, (int)backlog > 4096 ? 4096 : (int)backlog);
        if (r == 0) { sk->bound = 1; sk->lport = sk->tcb->lport; }
    }
    file_put(f);
    return r;
}

static int accept_ready(struct sock *sk) {
    return !sk->tcb || sk->tcb->state != TCP_LISTEN || sk->tcb->acceptq != NULL;
}

long sys_accept4(long fd, long uaddr, long ulen, long flags, long a4, long a5) {
    (void)a4; (void)a5;
    if (flags & ~(long)(SOCK_NONBLOCK | SOCK_CLOEXEC)) return -E_INVAL;
    struct file *f;
    long err = -E_BADF;
    struct sock *sk = sock_fd((int)fd, &f, &err);
    if (!sk) return err;
    long r;
    if (sk->type != SOCK_STREAM) { r = -E_OPNOTSUPP; goto out; }
    if (sk->tcb->state != TCP_LISTEN) { r = -E_INVAL; goto out; }
    for (;;) {
        if (sk->tcb && sk->tcb->state == TCP_LISTEN && sk->tcb->acceptq) break;
        if (!sk->tcb || sk->tcb->state != TCP_LISTEN) { r = -E_INVAL; goto out; }
        if (is_nonblock(f, 0)) { r = -E_AGAIN; goto out; }
        r = sock_wait(sk, accept_ready, sk->rcvtimeo_ms);
        if (r < 0) goto out;
    }
    struct tcb *c = tcp_accept(sk->tcb);
    struct sock *ns = sock_alloc(SOCK_STREAM, IPPROTO_TCP);
    if (!ns) {
        tcp_close(c, 1);
        r = -E_NOBUFS;
        goto out;
    }
    ns->rcvbuf = sk->rcvbuf;
    ns->sndbuf = sk->sndbuf;
    ns->nodelay = sk->nodelay;
    ns->reuseaddr = sk->reuseaddr;
    ns->ttl = sk->ttl;
    ns->tos = sk->tos;
    ns->laddr = c->laddr; ns->lport = c->lport;
    ns->raddr = c->raddr; ns->rport = c->rport;
    ns->bound = ns->connected = 1;
    tcp_attach(c, ns);
    c->nodelay = ns->nodelay;
    ip4_t ra = c->raddr;
    uint16_t rp = c->rport;
    r = install(ns, (int)flags);
    if (r >= 0 && uaddr) {
        long e = put_addr(uaddr, ulen, ra, rp);
        if (e < 0) { /* Linux keeps the connection but fails the call; we do the same */ fd_close((int)r); r = e; }
    }
out:
    file_put(f);
    return r;
}

long sys_accept(long fd, long uaddr, long ulen, long a3, long a4, long a5) {
    (void)a3; (void)a4; (void)a5;
    return sys_accept4(fd, uaddr, ulen, 0, 0, 0);
}

static int connect_done(struct sock *sk) {
    return !sk->tcb || (sk->tcb->state != TCP_SYN_SENT && sk->tcb->state != TCP_SYN_RCVD);
}

long sys_connect(long fd, long uaddr, long len, long a3, long a4, long a5) {
    (void)a3; (void)a4; (void)a5;
    struct file *f;
    long err = -E_BADF;
    struct sock *sk = sock_fd((int)fd, &f, &err);
    if (!sk) return err;
    ip4_t a = 0;
    uint16_t port = 0;
    int fam = 0;
    long r = get_addr(uaddr, len, &a, &port, &fam);
    if (r < 0) goto out;
    if (sk->type != SOCK_STREAM) {
        if (fam == AF_UNSPEC) {                         /* dissolve the association */
            sk->connected = 0;
            sk->raddr = 0;
            sk->rport = 0;
            r = 0;
            goto out;
        }
        if (sk->type == SOCK_DGRAM && port == 0) { r = -E_INVAL; goto out; }
        if ((a == IP4_BROADCAST || ip_is_broadcast(a)) && !sk->broadcast) { r = -E_ACCES; goto out; }
        struct netif *nif;
        ip4_t nh, src;
        r = route_lookup(a, &nif, &nh, &src);
        if (r < 0) goto out;
        if (sk->type == SOCK_DGRAM && !sk->bound && (r = udp_bind(sk, 0, 0)) < 0) goto out;
        /* Linux fixes the local address at connect time (getsockname shows it). */
        if (!sk->laddr && sk->type == SOCK_DGRAM) sk->laddr = src;
        sk->raddr = a;
        sk->rport = port;
        sk->connected = 1;
        sk->error = 0;
        rxq_purge(sk);                                  /* old datagrams from others */
        r = 0;
        goto out;
    }
    struct tcb *t = sk->tcb;
    if (fam != AF_INET) { r = -E_AFNOSUPPORT; goto out; }
    switch (t->state) {
    case TCP_CLOSED:
        /* After a failed attempt the error is reported once (the second connect() of the
         * non-blocking pattern); then a new attempt may be made, as on Linux. */
        if (t->error) { r = -take_error(sk); goto out; }
        if (t->was_established) { r = -E_ISCONN; goto out; }
        break;
    case TCP_SYN_SENT: case TCP_SYN_RCVD:
        r = is_nonblock(f, 0) ? -E_ALREADY : 0;
        if (r) goto out;
        goto wait;
    case TCP_LISTEN: r = -E_INVAL; goto out;
    default: r = -E_ISCONN; goto out;
    }
    if (port == 0) { r = -E_CONNREFUSED; goto out; }
    if (a == IP4_BROADCAST || ip_is_broadcast(a) || ip4_is_multicast(a)) { r = -E_NETUNREACH; goto out; }
    if (a == 0) a = IP4(127, 0, 0, 1);                 /* Linux: 0.0.0.0 means this host */
    t->nodelay = sk->nodelay;
    r = tcp_connect(t, a, port);
    if (r < 0) goto out;
    sk->bound = 1;
    sk->lport = t->lport;
    sk->laddr = t->laddr;
    if (is_nonblock(f, 0)) { r = -E_INPROGRESS; goto out; }
wait:
    r = sock_wait(sk, connect_done, sk->sndtimeo_ms);
    if (r == -E_AGAIN) { r = -E_INPROGRESS; goto out; }   /* SO_SNDTIMEO expired */
    if (r < 0) goto out;                                   /* EINTR: continues in background */
    if (t->state == TCP_CLOSED) {
        int e = take_error(sk);
        r = e ? -e : -E_CONNREFUSED;
    } else {
        sk->raddr = t->raddr;
        sk->rport = t->rport;
        sk->connected = 1;
        r = 0;
    }
out:
    file_put(f);
    return r;
}

long sys_shutdown(long fd, long how, long a2, long a3, long a4, long a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    struct file *f;
    long err = -E_BADF;
    struct sock *sk = sock_fd((int)fd, &f, &err);
    if (!sk) return err;
    long r = 0;
    if (how < 0 || how > 2) r = -E_INVAL;
    else if (sk->type == SOCK_STREAM) {
        struct tcb *t = sk->tcb;
        if (t->state == TCP_CLOSED || t->state == TCP_LISTEN || t->state == TCP_SYN_SENT) {
            r = -E_NOTCONN;
            if (t->state == TCP_LISTEN && how != 1) { sk->shut_rd = 1; r = 0; sock_wake(sk); }
        } else {
            r = tcp_shutdown(t, (int)how);
        }
    } else {
        if (!sk->connected) r = -E_NOTCONN;
        if (how != 1) sk->shut_rd = 1;
        if (how != 0) sk->shut_wr = 1;
        sock_wake(sk);
    }
    file_put(f);
    return r;
}

/* ---- data transfer -------------------------------------------------------------------- */

static int tcp_can_send(struct sock *sk) {
    struct tcb *t = sk->tcb;
    if (!t || t->error || sk->shut_wr) return 1;
    if (t->state == TCP_SYN_SENT || t->state == TCP_SYN_RCVD) return 0;
    return !tcp_sendable_state(t) || tcp_send_space(t) > 0;
}

static long tcp_send(struct file *f, struct sock *sk, struct uio *u, int flags) {
    size_t want = uio_resid(u);
    size_t total = 0;
    int nb = is_nonblock(f, flags);
    for (;;) {
        struct tcb *t = sk->tcb;
        if (t->error) {
            if (total) return (long)total;
            int e = take_error(sk);
            if (e == E_PIPE) sigpipe(flags);      /* as Linux's sk_stream_error() */
            return -e;
        }
        if (t->state == TCP_SYN_SENT || t->state == TCP_SYN_RCVD) {
            if (nb) return total ? (long)total : -E_AGAIN;
        } else if (sk->shut_wr || !tcp_sendable_state(t)) {
            if (total) return (long)total;
            if (!t->was_established && t->state == TCP_CLOSED) return -E_NOTCONN;
            sigpipe(flags);
            return -E_PIPE;
        } else if (total == want) {
            return (long)total;
        } else {
            uint32_t space = tcp_send_space(t);
            if (space) {
                size_t left = want - total;
                int n = tcp_append(t, u, left < space ? (uint32_t)left : space);
                if (n < 0) return total ? (long)total : n;
                total += (size_t)n;
                tcp_output(t);
                continue;
            }
            if (nb) return total ? (long)total : -E_AGAIN;
        }
        long r = sock_wait(sk, tcp_can_send, sk->sndtimeo_ms);
        if (r < 0) return total ? (long)total : r;
    }
}

static int tcp_can_recv(struct sock *sk) {
    struct tcb *t = sk->tcb;
    return !t || tcp_readable(t) || t->fin_rcvd || t->error || t->state == TCP_CLOSED || sk->shut_rd;
}

static long tcp_recv(struct file *f, struct sock *sk, struct uio *u, int flags) {
    struct tcb *t = sk->tcb;
    if (t->state == TCP_LISTEN) return -E_NOTCONN;
    if (t->state == TCP_CLOSED && !t->was_established && !t->error) return -E_NOTCONN;
    size_t want = uio_resid(u), total = 0;
    int nb = is_nonblock(f, flags);
    if (want == 0) return 0;
    for (;;) {
        t = sk->tcb;
        uint32_t avail = sk->shut_rd ? 0 : tcp_readable(t);
        if (avail) {
            size_t left = want - total;
            int n = tcp_read(t, u, left < avail ? (uint32_t)left : avail, (flags & MSG_PEEK) != 0);
            if (n < 0) return total ? (long)total : n;
            total += (size_t)n;
            if ((flags & MSG_PEEK) || total == want || !(flags & MSG_WAITALL)) return (long)total;
            continue;
        }
        if (t->error) {
            if (total) return (long)total;
            return -take_error(sk);
        }
        if (t->fin_rcvd || t->state == TCP_CLOSED || sk->shut_rd) return (long)total;  /* EOF */
        if (nb) return total ? (long)total : -E_AGAIN;
        long r = sock_wait(sk, tcp_can_recv, sk->rcvtimeo_ms);
        if (r < 0) return total ? (long)total : r;
    }
}

static int dgram_can_recv(struct sock *sk) { return sk->rxq.head || sk->error || sk->shut_rd; }

static long dgram_recv(struct file *f, struct sock *sk, struct uio *u, int flags, ip4_t *src,
                       uint16_t *sport, int *msg_flags) {
    for (;;) {
        struct pkt *p = sk->rxq.head;
        if (p) {
            size_t want = uio_resid(u);
            uint32_t n = p->len < want ? p->len : (uint32_t)want;
            if (uio_put(u, p->data, n) < 0) return -E_FAULT;
            if (src) *src = p->src;
            if (sport) *sport = p->sport;
            uint32_t real = p->len;
            if (real > n && msg_flags) *msg_flags |= MSG_TRUNC;
            if (!(flags & MSG_PEEK)) {
                pktq_pop(&sk->rxq);
                sockbuf_uncharge(p->size);
                pkt_free(p);
            }
            return (flags & MSG_TRUNC) ? (long)real : (long)n;
        }
        if (sk->error) return -take_error(sk);
        if (sk->shut_rd) return 0;
        if (is_nonblock(f, flags)) return -E_AGAIN;
        long r = sock_wait(sk, dgram_can_recv, sk->rcvtimeo_ms);
        if (r < 0) return r;
    }
}

static long dgram_send(struct sock *sk, struct uio *u, int flags, int has_addr, ip4_t dst,
                       uint16_t dport) {
    if (sk->shut_wr) { sigpipe(flags); return -E_PIPE; }
    if (sk->error) return -take_error(sk);
    if (!has_addr) {
        if (!sk->connected) return -E_DESTADDRREQ;
        dst = sk->raddr;
        dport = sk->rport;
    }
    if (sk->type == SOCK_DGRAM && dport == 0) return -E_INVAL;
    if ((dst == IP4_BROADCAST || ip_is_broadcast(dst)) && !sk->broadcast) return -E_ACCES;
    size_t len = uio_resid(u);
    if (len > DGRAM_MAX) return -E_MSGSIZE;
    if (sk->type == SOCK_DGRAM && !sk->bound) {
        long r = udp_bind(sk, 0, 0);
        if (r < 0) return r;
    }
    struct pkt *p = pkt_alloc((uint32_t)len);
    if (!p) return -E_NOBUFS;
    if (uio_get(u, pkt_put(p, (uint32_t)len), len) < 0) { pkt_free(p); return -E_FAULT; }
    int dontroute = sk->dontroute;
    if (flags & MSG_DONTROUTE) sk->dontroute = 1;
    long r = sk->type == SOCK_DGRAM ? udp_output(sk, p, dst, dport) : raw_output(sk, p, dst);
    sk->dontroute = dontroute;
    return r < 0 ? r : (long)len;
}

static long do_send(struct file *f, struct sock *sk, struct uio *u, int flags, int has_addr,
                    ip4_t dst, uint16_t dport) {
    if (flags & MSG_OOB) return -E_OPNOTSUPP;
    if (sk->type == SOCK_STREAM) return tcp_send(f, sk, u, flags);
    return dgram_send(sk, u, flags, has_addr, dst, dport);
}

static long do_recv(struct file *f, struct sock *sk, struct uio *u, int flags, ip4_t *src,
                    uint16_t *sport, int *msg_flags) {
    if (flags & MSG_OOB) return -E_INVAL;             /* no urgent data */
    if (sk->type == SOCK_STREAM) {
        if (src && sk->tcb) { *src = sk->tcb->raddr; *sport = sk->tcb->rport; }
        return tcp_recv(f, sk, u, flags);
    }
    return dgram_recv(f, sk, u, flags, src, sport, msg_flags);
}

#define RW_MAX 0x7ffff000L

long sys_sendto(long fd, long buf, long len, long flags, long uaddr, long alen) {
    struct file *f;
    long err = -E_BADF;
    struct sock *sk = sock_fd((int)fd, &f, &err);
    if (!sk) return err;
    if (len < 0 || len > RW_MAX) len = RW_MAX;
    ip4_t a = 0;
    uint16_t port = 0;
    int fam = AF_INET, has = 0;
    long r = 0;
    if (uaddr && sk->type != SOCK_STREAM) {
        r = get_addr(uaddr, alen, &a, &port, &fam);
        if (r == 0 && fam != AF_INET) r = -E_AFNOSUPPORT;
        has = 1;
    }
    if (r == 0) {
        struct io_buf b = { (char *)buf, (size_t)len, 0, 1 };
        struct uio u = { &b, 1, 0 };
        r = do_send(f, sk, &u, (int)flags, has, a, port);
    }
    file_put(f);
    return r;
}

long sys_recvfrom(long fd, long buf, long len, long flags, long uaddr, long ualen) {
    struct file *f;
    long err = -E_BADF;
    struct sock *sk = sock_fd((int)fd, &f, &err);
    if (!sk) return err;
    if (len < 0 || len > RW_MAX) len = RW_MAX;
    struct io_buf b = { (char *)buf, (size_t)len, 0, 1 };
    struct uio u = { &b, 1, 0 };
    ip4_t src = 0;
    uint16_t sport = 0;
    long r = do_recv(f, sk, &u, (int)flags, &src, &sport, NULL);
    if (r >= 0 && uaddr && ualen) {
        long e = put_addr(uaddr, ualen, src, sport);
        if (e < 0) r = e;
    }
    file_put(f);
    return r;
}

/* struct msghdr (Linux x86_64, 56 bytes) */
struct k_msghdr {
    uint64_t name;
    uint32_t namelen, pad0;
    uint64_t iov;
    uint64_t iovlen;
    uint64_t control;
    uint64_t controllen;
    int32_t flags, pad1;
};

static long msg_iov(const struct k_msghdr *m, struct io_buf **out) {
    if (m->iovlen > 1024) return -E_MSGSIZE;
    size_t n = (size_t)m->iovlen;
    struct io_buf *v = kzalloc(sizeof *v * (n ? n : 1));
    if (!v) return -E_NOMEM;
    uint64_t total = 0;
    for (size_t i = 0; i < n; i++) {
        struct k_iovec kv;
        if (copy_from_user(&kv, (const void *)(m->iov + i * sizeof kv), sizeof kv) < 0) { kfree(v); return -E_FAULT; }
        if ((int64_t)kv.iov_len < 0) { kfree(v); return -E_INVAL; }
        if (total + kv.iov_len > RW_MAX) kv.iov_len = RW_MAX - total;
        total += kv.iov_len;
        v[i] = (struct io_buf){ (char *)kv.iov_base, (size_t)kv.iov_len, 0, 1 };
    }
    *out = v;
    return (long)n;
}

long sys_sendmsg(long fd, long umsg, long flags, long a3, long a4, long a5) {
    (void)a3; (void)a4; (void)a5;
    struct file *f;
    long err = -E_BADF;
    struct sock *sk = sock_fd((int)fd, &f, &err);
    if (!sk) return err;
    struct k_msghdr m;
    struct io_buf *v = NULL;
    long r = copy_from_user(&m, (const void *)umsg, sizeof m) < 0 ? -E_FAULT : 0;
    if (r == 0) r = msg_iov(&m, &v);
    if (r >= 0) {
        int n = (int)r;
        ip4_t a = 0;
        uint16_t port = 0;
        int fam = AF_INET, has = 0;
        r = 0;
        if (m.name && m.namelen && sk->type != SOCK_STREAM) {
            r = get_addr((long)m.name, m.namelen, &a, &port, &fam);
            if (r == 0 && fam != AF_INET) r = -E_AFNOSUPPORT;
            has = 1;
        }
        if (r == 0) {
            struct uio u = { v, n, 0 };
            r = do_send(f, sk, &u, (int)flags, has, a, port);
        }
    }
    kfree(v);
    file_put(f);
    return r;
}

long sys_recvmsg(long fd, long umsg, long flags, long a3, long a4, long a5) {
    (void)a3; (void)a4; (void)a5;
    struct file *f;
    long err = -E_BADF;
    struct sock *sk = sock_fd((int)fd, &f, &err);
    if (!sk) return err;
    struct k_msghdr m;
    struct io_buf *v = NULL;
    long r = copy_from_user(&m, (const void *)umsg, sizeof m) < 0 ? -E_FAULT : 0;
    if (r == 0) r = msg_iov(&m, &v);
    if (r >= 0) {
        struct uio u = { v, (int)r, 0 };
        ip4_t src = 0;
        uint16_t sport = 0;
        int mflags = 0;
        r = do_recv(f, sk, &u, (int)flags, &src, &sport, &mflags);
        if (r >= 0) {
            /* msg_name: like recvfrom; msg_namelen is updated in the user's msghdr */
            if (m.name && m.namelen) {
                struct k_sockaddr_in sa;
                memset(&sa, 0, sizeof sa);
                sa.family = AF_INET;
                sa.port = htons16(sport);
                sa.addr = htonl32(src);
                uint32_t n = m.namelen < sizeof sa ? m.namelen : sizeof sa;
                if (copy_to_user((void *)m.name, &sa, n) < 0) r = -E_FAULT;
                m.namelen = sizeof sa;
            }
            m.controllen = 0;                       /* no ancillary data */
            m.flags = mflags;
            if (r >= 0 && copy_to_user((void *)umsg, &m, sizeof m) < 0) r = -E_FAULT;
        }
    }
    kfree(v);
    file_put(f);
    return r;
}

/* ---- names and options -------------------------------------------------------------------- */

long sys_getsockname(long fd, long uaddr, long ulen, long a3, long a4, long a5) {
    (void)a3; (void)a4; (void)a5;
    struct file *f;
    long err = -E_BADF;
    struct sock *sk = sock_fd((int)fd, &f, &err);
    if (!sk) return err;
    ip4_t a = sk->laddr;
    uint16_t p = sk->lport;
    if (sk->type == SOCK_STREAM && sk->tcb) { a = sk->tcb->laddr; p = sk->tcb->lport; }
    long r = put_addr(uaddr, ulen, a, p);
    file_put(f);
    return r;
}

long sys_getpeername(long fd, long uaddr, long ulen, long a3, long a4, long a5) {
    (void)a3; (void)a4; (void)a5;
    struct file *f;
    long err = -E_BADF;
    struct sock *sk = sock_fd((int)fd, &f, &err);
    if (!sk) return err;
    long r;
    if (sk->type == SOCK_STREAM) {
        struct tcb *t = sk->tcb;
        if (!t || t->state == TCP_CLOSED || t->state == TCP_LISTEN || t->state == TCP_SYN_SENT) r = -E_NOTCONN;
        else r = put_addr(uaddr, ulen, t->raddr, t->rport);
    } else {
        r = sk->connected ? put_addr(uaddr, ulen, sk->raddr, sk->rport) : -E_NOTCONN;
    }
    file_put(f);
    return r;
}

struct k_timeval { int64_t sec, usec; };

long sys_setsockopt(long fd, long level, long name, long uval, long len, long a5) {
    (void)a5;
    struct file *f;
    long err = -E_BADF;
    struct sock *sk = sock_fd((int)fd, &f, &err);
    if (!sk) return err;
    long r = 0;
    int v = 0;
    if (len < 0) { r = -E_INVAL; goto out; }
    int is_tv = level == SOL_SOCKET && (name == SO_RCVTIMEO || name == SO_SNDTIMEO);
    int is_linger = level == SOL_SOCKET && name == SO_LINGER;
    if (!is_tv && !is_linger) {
        if (len < (long)sizeof(int)) { r = -E_INVAL; goto out; }
        if (copy_from_user(&v, (const void *)uval, sizeof v) < 0) { r = -E_FAULT; goto out; }
    }
    if (level == SOL_SOCKET) {
        switch (name) {
        case SO_REUSEADDR: sk->reuseaddr = v != 0; if (sk->tcb) sk->tcb->reuseaddr = v != 0; break;
        case SO_REUSEPORT: break;                   /* accepted, no load balancing */
        case SO_BROADCAST: sk->broadcast = v != 0; break;
        case SO_KEEPALIVE: sk->keepalive = v != 0; break;   /* stored; no probes are sent */
        case SO_DONTROUTE: sk->dontroute = v != 0; break;
        case SO_OOBINLINE: break;
        case SO_SNDBUF: case SO_RCVBUF: {
            /* Linux doubles the value and clamps; TCP buffers are at most 64 KiB here
             * (no window scaling), 256 KiB for sending. */
            uint32_t b = v < 2048 ? 4096 : (uint32_t)v * 2;
            if (b > (1u << 20)) b = 1u << 20;
            if (name == SO_SNDBUF) sk->sndbuf = b; else sk->rcvbuf = b;
            if (sk->tcb && name == SO_RCVBUF && !sk->tcb->rcvbuf.buf)
                sk->tcb->rcvbuf_size = b > 65536 ? 65536 : b;
            break;
        }
        case SO_RCVLOWAT: case SO_SNDLOWAT: break;
        case SO_RCVTIMEO: case SO_SNDTIMEO: {
            struct k_timeval tv;
            if (len < (long)sizeof tv) { r = -E_INVAL; break; }
            if (copy_from_user(&tv, (const void *)uval, sizeof tv) < 0) { r = -E_FAULT; break; }
            if (tv.usec < 0 || tv.usec >= 1000000 || tv.sec < 0) { r = -33; break; }   /* EDOM */
            uint64_t ms = (uint64_t)tv.sec * 1000 + (uint64_t)(tv.usec + 999) / 1000;
            if (name == SO_RCVTIMEO) sk->rcvtimeo_ms = ms; else sk->sndtimeo_ms = ms;
            break;
        }
        case SO_LINGER: {
            int l[2];
            if (len < (long)sizeof l) { r = -E_INVAL; break; }
            if (copy_from_user(l, (const void *)uval, sizeof l) < 0) { r = -E_FAULT; break; }
            sk->linger_on = l[0] != 0;
            sk->linger_s = l[1] < 0 ? 0 : l[1];
            break;
        }
        default: r = -E_NOPROTOOPT;
        }
    } else if (level == SOL_IP) {
        switch (name) {
        case IP_TTL: if (v < -1 || v > 255 || v == 0) r = -E_INVAL; else sk->ttl = v == -1 ? 0 : (uint8_t)v; break;
        case IP_TOS: sk->tos = (uint8_t)v; break;
        default: r = -E_NOPROTOOPT;
        }
    } else if (level == SOL_TCP) {
        if (sk->type != SOCK_STREAM) { r = -E_OPNOTSUPP; goto out; }
        switch (name) {
        case TCP_NODELAY:
            sk->nodelay = v != 0;
            if (sk->tcb) { sk->tcb->nodelay = v != 0; if (v) tcp_output(sk->tcb); }
            break;
        case TCP_MAXSEG: if (v < 64 || v > 65495) r = -E_INVAL; break;   /* accepted */
        case TCP_KEEPIDLE: case TCP_KEEPINTVL: case TCP_KEEPCNT: break;
        case TCP_SYNCNT: if (v < 1 || v > 127) r = -E_INVAL; else sk->syncnt = v; break;
        default: r = -E_NOPROTOOPT;
        }
    } else {
        r = -E_NOPROTOOPT;
    }
out:
    file_put(f);
    return r;
}

long sys_getsockopt(long fd, long level, long name, long uval, long ulen, long a5) {
    (void)a5;
    struct file *f;
    long err = -E_BADF;
    struct sock *sk = sock_fd((int)fd, &f, &err);
    if (!sk) return err;
    int32_t len;
    long r = 0;
    if (copy_from_user(&len, (const void *)ulen, sizeof len) < 0) { r = -E_FAULT; goto out; }
    if (len < 0) { r = -E_INVAL; goto out; }
    union { int i; struct k_timeval tv; int l[2]; } val;
    uint32_t vlen = sizeof(int);
    memset(&val, 0, sizeof val);
    if (level == SOL_SOCKET) {
        switch (name) {
        case SO_TYPE: val.i = sk->type; break;
        case SO_PROTOCOL: val.i = sk->protocol; break;
        case SO_DOMAIN: val.i = AF_INET; break;
        case SO_ERROR: val.i = take_error(sk); break;
        case SO_REUSEADDR: val.i = sk->reuseaddr; break;
        case SO_BROADCAST: val.i = sk->broadcast; break;
        case SO_KEEPALIVE: val.i = sk->keepalive; break;
        case SO_DONTROUTE: val.i = sk->dontroute; break;
        case SO_SNDBUF: val.i = (int)sk->sndbuf; break;
        case SO_RCVBUF: val.i = (int)sk->rcvbuf; break;
        case SO_RCVLOWAT: case SO_SNDLOWAT: val.i = 1; break;
        case SO_ACCEPTCONN: val.i = sk->tcb && sk->tcb->state == TCP_LISTEN; break;
        case SO_RCVTIMEO: case SO_SNDTIMEO: {
            uint64_t ms = name == SO_RCVTIMEO ? sk->rcvtimeo_ms : sk->sndtimeo_ms;
            val.tv.sec = (int64_t)(ms / 1000);
            val.tv.usec = (int64_t)(ms % 1000) * 1000;
            vlen = sizeof val.tv;
            break;
        }
        case SO_LINGER: val.l[0] = sk->linger_on; val.l[1] = sk->linger_s; vlen = sizeof val.l; break;
        default: r = -E_NOPROTOOPT;
        }
    } else if (level == SOL_IP) {
        switch (name) {
        case IP_TTL: val.i = sk->ttl ? sk->ttl : IP_DEFAULT_TTL; break;
        case IP_TOS: val.i = sk->tos; break;
        default: r = -E_NOPROTOOPT;
        }
    } else if (level == SOL_TCP && sk->type == SOCK_STREAM) {
        switch (name) {
        case TCP_NODELAY: val.i = sk->nodelay; break;
        case TCP_MAXSEG: val.i = sk->tcb ? (int)sk->tcb->mss : 536; break;
        case TCP_SYNCNT: val.i = sk->syncnt ? sk->syncnt : 5; break;
        case TCP_KEEPIDLE: val.i = 7200; break;
        case TCP_KEEPINTVL: val.i = 75; break;
        case TCP_KEEPCNT: val.i = 9; break;
        default: r = -E_NOPROTOOPT;
        }
    } else {
        r = level == SOL_TCP ? -E_OPNOTSUPP : -E_NOPROTOOPT;
    }
    if (r == 0) {
        uint32_t n = (uint32_t)len < vlen ? (uint32_t)len : vlen;
        if (copy_to_user((void *)uval, &val, n) < 0 || copy_to_user((void *)ulen, &n, sizeof n) < 0)
            r = -E_FAULT;
    }
out:
    file_put(f);
    return r;
}
