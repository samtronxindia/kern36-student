/* net_libc_test - the socket API, address conversion and resolver of libk36c.
 *
 * Built with OUR C library and run twice (same ABI): on the Linux build host, where it
 * checks the library against Linux's kernel, and inside kern36, where the very same
 * expectations check kern36's sockets. Usage:
 *
 *   net_libc_test [-d DNS_IP:PORT] [-x] [-s]
 *     -d  also test the resolver against kernel/tests/net/fakedns.py at that address
 *     -s  the DNS server is behind QEMU user networking (no ICMP errors come back)
 *     -x  extended (slow) checks: a resolver timeout
 *
 * Prints "PASS name" / "FAIL name: why" lines and a summary; exit status = failures. */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int pass, fail;
static int slirp;           /* -s: QEMU user networking, which never sends ICMP errors */
#define CHECK(name, cond, ...) do { if (cond) { pass++; printf("PASS %s\n", name); } \
    else { fail++; printf("FAIL %s: ", name); printf(__VA_ARGS__); printf(" (errno %d %s)\n", errno, strerror(errno)); } } while (0)

static long ms_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000;
}

static void t_inet(void) {
    struct in_addr a;
    CHECK("pton basic", inet_pton(AF_INET, "10.0.2.15", &a) == 1 && a.s_addr == htonl(0x0a00020f), "%x", a.s_addr);
    CHECK("pton 255", inet_pton(AF_INET, "255.255.255.255", &a) == 1 && a.s_addr == 0xffffffff, "x");
    const char *bad[] = { "256.1.1.1", "1.2.3", "1.2.3.4.5", "01.2.3.4", "1.2.3.4 ", "", "a.b.c.d", "1..2.3", "-1.2.3.4", "1.2.3.0x4" };
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        char n[64];
        snprintf(n, sizeof n, "pton rejects '%s'", bad[i]);
        CHECK(n, inet_pton(AF_INET, bad[i], &a) == 0, "accepted");
    }
    errno = 0;
    CHECK("pton AF_INET6 unsupported", inet_pton(AF_INET6, "::1", &a) == -1 && errno == EAFNOSUPPORT, "x");
    char buf[16];
    a.s_addr = htonl(0xc0a80001);
    CHECK("ntop", inet_ntop(AF_INET, &a, buf, sizeof buf) && !strcmp(buf, "192.168.0.1"), "%s", buf);
    CHECK("ntop ENOSPC", inet_ntop(AF_INET, &a, buf, 8) == NULL && errno == ENOSPC, "x");
    CHECK("aton short form", inet_aton("127.1", &a) && a.s_addr == htonl(0x7f000001), "%x", a.s_addr);
    CHECK("aton hex/octal", inet_aton("0x7f.0.0.010", &a) && a.s_addr == htonl(0x7f000008), "%x", a.s_addr);
    CHECK("aton one number", inet_aton("3232235777", &a) && a.s_addr == htonl(0xc0a80101), "%x", a.s_addr);
    CHECK("aton rejects 1.256.1.1", !inet_aton("1.256.1.1", &a), "accepted");
    CHECK("inet_addr none", inet_addr("x") == INADDR_NONE, "x");
    a.s_addr = htonl(0x01020304);
    CHECK("ntoa", !strcmp(inet_ntoa(a), "1.2.3.4"), "%s", inet_ntoa(a));
    CHECK("htons", htons(0x1234) == 0x3412 && ntohl(htonl(0xdeadbeef)) == 0xdeadbeef, "x");
}

static void t_gai(void) {
    struct addrinfo h = { 0 }, *r;
    h.ai_socktype = SOCK_STREAM;
    int g = getaddrinfo("10.9.8.7", "80", &h, &r);
    CHECK("gai numeric", g == 0 && r->ai_family == AF_INET && !r->ai_next &&
          ((struct sockaddr_in *)r->ai_addr)->sin_port == htons(80) &&
          ((struct sockaddr_in *)r->ai_addr)->sin_addr.s_addr == htonl(0x0a090807), "g=%d", g);
    if (!g) freeaddrinfo(r);
    h.ai_flags = AI_PASSIVE;
    g = getaddrinfo(NULL, "http", &h, &r);
    CHECK("gai passive + service name", g == 0 && ((struct sockaddr_in *)r->ai_addr)->sin_addr.s_addr == 0 &&
          ((struct sockaddr_in *)r->ai_addr)->sin_port == htons(80), "g=%d", g);
    if (!g) freeaddrinfo(r);
    h.ai_flags = 0;
    g = getaddrinfo(NULL, "8080", &h, &r);
    CHECK("gai NULL host = loopback", g == 0 && ((struct sockaddr_in *)r->ai_addr)->sin_addr.s_addr == htonl(INADDR_LOOPBACK), "g=%d", g);
    if (!g) freeaddrinfo(r);
    memset(&h, 0, sizeof h);
    g = getaddrinfo("1.2.3.4", "53", &h, &r);
    int n = 0;
    for (struct addrinfo *p = g ? NULL : r; p; p = p->ai_next) n++;
    CHECK("gai socktype 0 -> stream+dgram", g == 0 && n == 2, "g=%d n=%d", g, n);
    if (!g) freeaddrinfo(r);
    h.ai_flags = AI_NUMERICHOST;
    CHECK("gai AI_NUMERICHOST", getaddrinfo("example.invalid", "80", &h, &r) == EAI_NONAME, "x");
    h.ai_flags = 0;
    h.ai_family = AF_INET6;
    CHECK("gai AF_INET6 -> EAI_FAMILY", getaddrinfo("1.2.3.4", "80", &h, &r) == EAI_FAMILY, "x");
    h.ai_family = 0;
    h.ai_socktype = SOCK_STREAM;
    CHECK("gai bad service", getaddrinfo("1.2.3.4", "nosuchservice", &h, &r) == EAI_SERVICE, "x");
    CHECK("gai port range", getaddrinfo("1.2.3.4", "70000", &h, &r) == EAI_SERVICE, "x");
    CHECK("gai both NULL", getaddrinfo(NULL, NULL, &h, &r) == EAI_NONAME, "x");
    h.ai_flags = 0x8000;
    CHECK("gai bad flags", getaddrinfo("1.2.3.4", "1", &h, &r) == EAI_BADFLAGS, "x");
    CHECK("gai_strerror", strlen(gai_strerror(EAI_AGAIN)) > 5, "x");
    struct sockaddr_in sa = { 0 };
    sa.sin_family = AF_INET;
    sa.sin_port = htons(443);
    sa.sin_addr.s_addr = htonl(0x7f000001);
    char host[64], serv[32];
    g = getnameinfo((struct sockaddr *)&sa, sizeof sa, host, sizeof host, serv, sizeof serv, NI_NUMERICHOST | NI_NUMERICSERV);
    CHECK("getnameinfo numeric", g == 0 && !strcmp(host, "127.0.0.1") && !strcmp(serv, "443"), "%s %s", host, serv);
    struct servent *se = getservbyname("domain", "udp");
    CHECK("getservbyname", se && se->s_port == htons(53), "x");
}

static void t_hosts(void) {
    char path[] = "/tmp/net_libc_hosts";
    FILE *f = fopen(path, "w");
    if (!f) { CHECK("hosts file", 0, "cannot write %s", path); return; }
    fprintf(f, "# comment\n127.0.0.1 localhost\n10.20.30.40 web.example.lan web  # alias\n::1 ip6-localhost\n");
    fclose(f);
    setenv("K36_HOSTS", path, 1);
    struct hostent *h = gethostbyname("web");
    CHECK("hosts alias", h && h->h_addr_list[0] && ((struct in_addr *)h->h_addr_list[0])->s_addr == htonl(0x0a141e28) &&
          !strcmp(h->h_name, "web.example.lan"), "h=%p", (void *)h);
    struct in_addr a = { htonl(0x0a141e28) };
    h = gethostbyaddr(&a, 4, AF_INET);
    CHECK("hosts reverse", h && !strcmp(h->h_name, "web.example.lan"), "x");
    struct addrinfo hints = { 0 }, *r;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_CANONNAME;
    int g = getaddrinfo("WEB.example.lan", "80", &hints, &r);
    CHECK("gai via hosts, case-insensitive, canonname", g == 0 && r->ai_canonname && !strcmp(r->ai_canonname, "web.example.lan"), "g=%d", g);
    if (!g) freeaddrinfo(r);
    unlink(path);
}

static void t_dns(const char *server, int extended) {
    char ip[64];
    snprintf(ip, sizeof ip, "%s", server);
    char *colon = strchr(ip, ':');
    if (colon) { *colon = 0; setenv("K36_DNS_PORT", colon + 1, 1); }
    FILE *f = fopen("/tmp/net_libc_resolv", "w");
    fprintf(f, "nameserver %s\noptions timeout:2 attempts:1\n", ip);
    fclose(f);
    setenv("K36_RESOLV_CONF", "/tmp/net_libc_resolv", 1);
    setenv("K36_HOSTS", "/nonexistent", 1);
    struct hostent *h = gethostbyname("host.test");
    CHECK("dns A", h && ((struct in_addr *)h->h_addr_list[0])->s_addr == htonl(0x0a010101), "h_errno %d", h_errno);
    h = gethostbyname("multi.test");
    int n = 0;
    while (h && h->h_addr_list[n]) n++;
    CHECK("dns 3 A records", n == 3, "n=%d", n);
    h = gethostbyname("www.chain.test");
    CHECK("dns CNAME chain in one answer", h && !strcmp(h->h_name, "b.chain.test") &&
          ((struct in_addr *)h->h_addr_list[0])->s_addr == htonl(0x0a030303) && h->h_aliases[0] && h->h_aliases[1], "x");
    h = gethostbyname("split.test");
    CHECK("dns CNAME re-query", h && !strcmp(h->h_name, "far.test") &&
          ((struct in_addr *)h->h_addr_list[0])->s_addr == htonl(0x0a040404), "h_errno %d", h_errno);
    h = gethostbyname("loop.test");
    CHECK("dns CNAME loop fails", !h, "resolved");
    struct addrinfo hints = { 0 }, *r;
    hints.ai_socktype = SOCK_STREAM;
    CHECK("dns NXDOMAIN -> EAI_NONAME", getaddrinfo("nosuch.test", "80", &hints, &r) == EAI_NONAME, "x");
    CHECK("dns NODATA -> EAI_NODATA", getaddrinfo("nodata.test", "80", &hints, &r) == EAI_NODATA, "x");
    CHECK("dns SERVFAIL -> EAI_FAIL", getaddrinfo("fail.test", "80", &hints, &r) == EAI_FAIL, "x");
    h = gethostbyname("wrongid.test");
    CHECK("dns ignores a wrong id", h && ((struct in_addr *)h->h_addr_list[0])->s_addr == htonl(0x0a050505), "x");
    h = gethostbyname("trunc.test");
    CHECK("dns uses a truncated answer", h && ((struct in_addr *)h->h_addr_list[0])->s_addr == htonl(0x0a060606), "x");
    h = gethostbyname("evil.test");
    CHECK("dns compression loop rejected", !h, "resolved");
    h = gethostbyname("garbage.test");
    CHECK("dns garbage rejected", !h, "resolved");
    hints.ai_flags = AI_CANONNAME;
    int g = getaddrinfo("www.chain.test", "http", &hints, &r);
    CHECK("gai canonname from CNAME", g == 0 && !strcmp(r->ai_canonname, "b.chain.test"), "g=%d", g);
    if (!g) freeaddrinfo(r);
    if (extended) {
        long t0 = ms_now();
        h = gethostbyname("slow.test");
        long dt = ms_now() - t0;
        CHECK("dns timeout -> TRY_AGAIN in ~2 s", !h && h_errno == TRY_AGAIN && dt >= 1800 && dt < 5000, "dt=%ld h_errno=%d", dt, h_errno);
    }
    /* a server port nobody listens on: ICMP port unreachable -> fails fast, no timeout */
    setenv("K36_DNS_PORT", "9", 1);
    long t0 = ms_now();
    h = gethostbyname("host.test");
    long dt = ms_now() - t0;
    CHECK("dns refused fails fast", !h && (dt < 1500 || slirp), "dt=%ld", dt);
    unsetenv("K36_DNS_PORT");
    unsetenv("K36_RESOLV_CONF");
    unsetenv("K36_HOSTS");
}

/* ---- sockets over the loopback interface ------------------------------------------------- */

static int tcp_listener(int *port) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = { 0 };
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(s, (struct sockaddr *)&a, sizeof a) < 0 || listen(s, 8) < 0) return -1;
    socklen_t l = sizeof a;
    getsockname(s, (struct sockaddr *)&a, &l);
    *port = ntohs(a.sin_port);
    return s;
}

static int tcp_dial(int port, int flags) {
    int s = socket(AF_INET, SOCK_STREAM | flags, 0);
    struct sockaddr_in a = { 0 };
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(s, (struct sockaddr *)&a, sizeof a) < 0 && errno != EINPROGRESS) { close(s); return -1; }
    return s;
}

static void t_tcp(void) {
    int port = 0;
    int ls = tcp_listener(&port);
    CHECK("tcp listen", ls >= 0 && port > 0, "x");
    int c = tcp_dial(port, 0);
    CHECK("tcp connect", c >= 0, "x");
    struct sockaddr_in pa;
    socklen_t pl = sizeof pa;
    int s = accept4(ls, (struct sockaddr *)&pa, &pl, SOCK_CLOEXEC);
    CHECK("tcp accept4 + peer address", s >= 0 && pl == sizeof pa && pa.sin_addr.s_addr == htonl(INADDR_LOOPBACK) &&
          fcntl(s, F_GETFD) == FD_CLOEXEC, "s=%d", s);
    struct sockaddr_in la, ra;
    socklen_t ll = sizeof la, rl = sizeof ra;
    getsockname(c, (struct sockaddr *)&la, &ll);
    getpeername(s, (struct sockaddr *)&ra, &rl);
    CHECK("tcp getsockname == peer's getpeername", la.sin_port == ra.sin_port && la.sin_port == pa.sin_port, "x");
    CHECK("tcp send", send(c, "hello", 5, 0) == 5, "x");
    char b[64] = "";
    CHECK("tcp MSG_PEEK", recv(s, b, sizeof b, MSG_PEEK) == 5 && !memcmp(b, "hello", 5), "x");
    int avail = -1;
    ioctl(s, FIONREAD, &avail);
    CHECK("tcp FIONREAD", avail == 5, "avail=%d", avail);
    memset(b, 0, sizeof b);
    CHECK("tcp recv after peek", recv(s, b, 3, 0) == 3 && !memcmp(b, "hel", 3) && read(s, b, 10) == 2, "x");
    CHECK("tcp MSG_DONTWAIT EAGAIN", recv(s, b, 10, MSG_DONTWAIT) == -1 && errno == EAGAIN, "x");
    int one = 1, v = 0;
    socklen_t vl = sizeof v;
    CHECK("tcp TCP_NODELAY", setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one) == 0 &&
          getsockopt(c, IPPROTO_TCP, TCP_NODELAY, &v, &vl) == 0 && v == 1, "v=%d", v);
    vl = sizeof v;
    CHECK("SO_TYPE", getsockopt(c, SOL_SOCKET, SO_TYPE, &v, &vl) == 0 && v == SOCK_STREAM, "x");
    /* a larger transfer through writev/readv-sized buffers, with a checksum */
    size_t big = 1 << 20;
    unsigned char *src = malloc(big), *dst = malloc(big);
    for (size_t i = 0; i < big; i++) src[i] = (unsigned char)(i * 7 + (i >> 9));
    pid_t pid = fork();
    if (pid == 0) {
        size_t off = 0;
        while (off < big) { ssize_t w = write(c, src + off, big - off > 10000 ? 10000 : big - off); if (w <= 0) _exit(1); off += (size_t)w; }
        shutdown(c, SHUT_WR);
        char x;
        _exit(read(c, &x, 1) == 1 && x == 'k' ? 0 : 2);
    }
    size_t got = 0;
    for (;;) { ssize_t n = read(s, dst + got, big - got); if (n <= 0) break; got += (size_t)n; if (got == big) { char x; if (read(s, &x, 1) != 0) got = 0; break; } }
    CHECK("tcp 1 MiB + half-close EOF", got == big && !memcmp(src, dst, big), "got=%zu", got);
    CHECK("tcp write after peer half-closed", write(s, "k", 1) == 1, "x");
    int st;
    waitpid(pid, &st, 0);
    CHECK("tcp child saw reply after its shutdown", WIFEXITED(st) && WEXITSTATUS(st) == 0, "st=%x", st);
    free(src);
    free(dst);
    close(c);
    CHECK("tcp EOF after close", read(s, b, 1) == 0, "x");
    signal(SIGPIPE, SIG_IGN);
    /* RST: peer closed with unread data -> our write eventually fails */
    c = tcp_dial(port, 0);
    int s2 = accept(ls, NULL, NULL);
    send(c, "x", 1, 0);
    usleep(100000);
    close(s2);                                  /* unread byte: RST */
    usleep(100000);
    errno = 0;
    ssize_t r1 = recv(c, b, 1, 0);
    CHECK("tcp RST -> ECONNRESET", r1 == -1 && errno == ECONNRESET, "r=%zd", r1);
    errno = 0;
    ssize_t w = send(c, "y", 1, 0);
    CHECK("tcp write after RST -> EPIPE", w == -1 && errno == EPIPE, "w=%zd", w);
    close(c);
    /* refused, non-blocking */
    close(ls);
    usleep(50000);
    c = tcp_dial(port, SOCK_NONBLOCK);
    CHECK("tcp nonblocking connect", c >= 0, "x");
    struct pollfd p = { c, POLLOUT, 0 };
    poll(&p, 1, 2000);
    v = 0;
    vl = sizeof v;
    getsockopt(c, SOL_SOCKET, SO_ERROR, &v, &vl);
    CHECK("tcp refused -> SO_ERROR ECONNREFUSED", v == ECONNREFUSED && (p.revents & (POLLERR | POLLHUP)), "v=%d rev=%x", v, p.revents);
    close(c);
    c = tcp_dial(port, 0);
    CHECK("tcp blocking connect refused", c < 0 && errno == ECONNREFUSED, "c=%d", c);
    /* bind conflicts */
    int a1 = socket(AF_INET, SOCK_STREAM, 0), a2 = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in sa = { 0 };
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(a1, (struct sockaddr *)&sa, sizeof sa);
    socklen_t sl = sizeof sa;
    getsockname(a1, (struct sockaddr *)&sa, &sl);
    listen(a1, 1);
    CHECK("tcp EADDRINUSE", bind(a2, (struct sockaddr *)&sa, sizeof sa) == -1 && errno == EADDRINUSE, "x");
    close(a1);
    close(a2);
    int raw = socket(AF_INET, SOCK_STREAM, 0);
    CHECK("tcp recv unconnected -> ENOTCONN", recv(raw, b, 1, 0) == -1 && errno == ENOTCONN, "x");
    CHECK("tcp getpeername unconnected", getpeername(raw, (struct sockaddr *)&sa, &sl) == -1 && errno == ENOTCONN, "x");
    close(raw);
    CHECK("socket bad family", socket(12345, SOCK_STREAM, 0) == -1 && errno == EAFNOSUPPORT, "x");
    CHECK("ENOTSOCK", send(1, "x", 0, 0) == -1 && errno == ENOTSOCK, "x");
}

static void on_alarm(int s) { (void)s; }

/* SIGALRM to this process after ms milliseconds (a child does it: no alarm() in libk36c). */
static pid_t alarm_later(int ms) {
    pid_t me = getpid(), pid = fork();
    if (pid == 0) { usleep((useconds_t)ms * 1000); kill(me, SIGALRM); _exit(0); }
    return pid;
}

/* SO_RCVTIMEO / SO_SNDTIMEO, EINTR from a signal, SIGPIPE delivery. */
static void t_blocking(void) {
    int port;
    int ls = tcp_listener(&port);
    int c = tcp_dial(port, 0);
    int s = accept(ls, NULL, NULL);
    struct timeval tv = { 0, 300000 };
    CHECK("SO_RCVTIMEO set/get", setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv) == 0, "x");
    struct timeval got = { 0, 0 };
    socklen_t gl = sizeof got;
    getsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &got, &gl);
    CHECK("SO_RCVTIMEO read back", got.tv_sec == 0 && got.tv_usec == 300000, "%ld.%06ld", (long)got.tv_sec, (long)got.tv_usec);
    char b[8];
    long t0 = ms_now();
    ssize_t n = recv(s, b, sizeof b, 0);
    long dt = ms_now() - t0;
    CHECK("SO_RCVTIMEO: recv times out with EAGAIN", n == -1 && errno == EAGAIN && dt >= 250 && dt < 2000, "n=%zd dt=%ld", n, dt);
    tv.tv_usec = 0;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_alarm;               /* no SA_RESTART: the call must fail with EINTR */
    sigaction(SIGALRM, &sa, NULL);
    pid_t k = alarm_later(1000);
    t0 = ms_now();
    n = recv(s, b, sizeof b, 0);
    dt = ms_now() - t0;
    waitpid(k, NULL, 0);
    CHECK("blocking recv interrupted by a signal -> EINTR", n == -1 && errno == EINTR && dt >= 800, "n=%zd dt=%ld", n, dt);
    /* accept() is interruptible too */
    k = alarm_later(1000);
    n = accept(ls, NULL, NULL);
    int e = errno;
    waitpid(k, NULL, 0);
    errno = e;
    CHECK("blocking accept interrupted by a signal -> EINTR", n == -1 && errno == EINTR, "n=%zd", n);
    signal(SIGALRM, SIG_DFL);
    /* SIGPIPE: a write to a connection the peer reset kills a process that does not ignore it */
    close(s);
    usleep(100000);
    pid_t pid = fork();
    if (pid == 0) {
        signal(SIGPIPE, SIG_DFL);
        for (int i = 0; i < 50; i++) { if (write(c, "x", 1) < 0) _exit(errno == EPIPE ? 3 : 4); usleep(20000); }
        _exit(5);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    CHECK("write after the peer closed: SIGPIPE kills the writer", WIFSIGNALED(st) && WTERMSIG(st) == SIGPIPE, "status %x", st);
    close(c);
    close(ls);
}

static void t_udp(void) {
    int a = socket(AF_INET, SOCK_DGRAM, 0), b = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in sa = { 0 };
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK("udp bind", bind(a, (struct sockaddr *)&sa, sizeof sa) == 0, "x");
    socklen_t l = sizeof sa;
    getsockname(a, (struct sockaddr *)&sa, &l);
    CHECK("udp sendto", sendto(b, "ping", 4, 0, (struct sockaddr *)&sa, sizeof sa) == 4, "x");
    char buf[16];
    struct sockaddr_in from;
    socklen_t fl = sizeof from;
    ssize_t n = recvfrom(a, buf, 2, 0, (struct sockaddr *)&from, &fl);
    CHECK("udp truncating recvfrom", n == 2 && !memcmp(buf, "pi", 2) && fl == sizeof from, "n=%zd", n);
    CHECK("udp datagram consumed", recv(a, buf, 16, MSG_DONTWAIT) == -1 && errno == EAGAIN, "x");
    sendto(b, "pong!", 5, 0, (struct sockaddr *)&sa, sizeof sa);
    struct msghdr m = { 0 };
    struct iovec iov[2] = { { buf, 2 }, { buf + 8, 8 } };
    m.msg_name = &from;
    m.msg_namelen = sizeof from;
    m.msg_iov = iov;
    m.msg_iovlen = 2;
    n = recvmsg(a, &m, 0);
    CHECK("udp recvmsg scatter", n == 5 && !memcmp(buf, "po", 2) && !memcmp(buf + 8, "ng!", 3), "n=%zd", n);
    connect(b, (struct sockaddr *)&sa, sizeof sa);
    CHECK("udp connected send", send(b, "x", 1, 0) == 1 && recv(a, buf, 16, 0) == 1, "x");
    /* port unreachable reported to a connected socket */
    close(a);
    send(b, "y", 1, 0);
    usleep(100000);
    errno = 0;
    n = recv(b, buf, 16, MSG_DONTWAIT);
    CHECK("udp ECONNREFUSED on connected socket", n == -1 && errno == ECONNREFUSED, "n=%zd", n);
    struct sockaddr_in bc = { 0 };
    bc.sin_family = AF_INET;
    bc.sin_port = htons(9);
    bc.sin_addr.s_addr = INADDR_BROADCAST;
    int c = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK("udp broadcast needs SO_BROADCAST", sendto(c, "z", 1, 0, (struct sockaddr *)&bc, sizeof bc) == -1 && errno == EACCES, "x");
    CHECK("udp EDESTADDRREQ", send(c, "z", 1, 0) == -1 && errno == EDESTADDRREQ, "x");
    close(b);
    close(c);
}

static void t_select(void) {
    int p[2];
    if (pipe(p) < 0) return;
    fd_set r;
    FD_ZERO(&r);
    FD_SET(p[0], &r);
    struct timeval tv = { 0, 100000 };
    long t0 = ms_now();
    int n = select(p[0] + 1, &r, NULL, NULL, &tv);
    long dt = ms_now() - t0;
    CHECK("select timeout", n == 0 && !FD_ISSET(p[0], &r) && dt >= 90 && dt < 1000, "n=%d dt=%ld", n, dt);
    if (write(p[1], "a", 1) != 1) return;
    FD_SET(p[0], &r);
    fd_set w;
    FD_ZERO(&w);
    FD_SET(p[1], &w);
    tv.tv_sec = 1;
    n = select(p[1] + 1, &r, &w, NULL, &tv);
    CHECK("select read+write ready", n == 2 && FD_ISSET(p[0], &r) && FD_ISSET(p[1], &w), "n=%d", n);
    close(p[1]);
    FD_ZERO(&r);
    FD_SET(p[1], &r);
    CHECK("select EBADF", select(p[1] + 1, &r, NULL, NULL, &tv) == -1 && errno == EBADF, "x");
    close(p[0]);
}

int main(int argc, char **argv) {
    const char *dns = NULL;
    int extended = 0, c;
    while ((c = getopt(argc, argv, "d:xs")) != -1) {
        if (c == 'd') dns = optarg;
        else if (c == 's') slirp = 1;
        else if (c == 'x') extended = 1;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    t_inet();
    t_gai();
    t_hosts();
    t_select();
    t_tcp();
    t_blocking();
    t_udp();
    if (dns) t_dns(dns, extended);
    printf("net_libc_test: %d passed, %d failed\n", pass, fail);
    return fail;
}
