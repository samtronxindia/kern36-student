/* nettool - helper for the network tests (kernel/tests/net/), run inside kern36.
 *
 *   nettool sha256 FILE...                SHA-256 of files ("-" = stdin)
 *   nettool tcpsink PORT [CONNS]          accept CONNS (1) connections one after another;
 *                                         read each to EOF; print "RECV n sha"; answer
 *                                         "OK n sha\n"; close
 *   nettool tcpsrc HOST PORT N [SEED]     connect, send N pattern bytes, shutdown(WR), print the
 *                                         reply and "SENT n sha"
 *   nettool udpsink PORT [COUNT]          print "UDP n sha from" per datagram
 *   nettool udpecho PORT                  echo datagrams back forever
 *   nettool udpping HOST PORT COUNT SIZE  send to an echo server, check every reply
 *   nettool connect HOST PORT [SYNCNT]    print the connect() result as an errno name
 *   nettool hold HOST PORT [unread]       connect (optionally read nothing), sleep forever
 *   nettool pollmany N                    N loopback TCP pairs; poll()/select() readiness
 *   nettool forkclose                     a socket shared across fork, closed in every order
 *   nettool stress N [PAR]                N loopback connections (PAR at a time): connect,
 *                                         1 KiB each way, close; checks the data
 *   nettool counts                        "sockets tcbs pkts sockbuf memfree_kb" on one line
 *   nettool perms                         what an unprivileged user may not do
 * Exit status 0 on success. Owned by networking. */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <net/if.h>
#include <poll.h>
#include <sha256.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <k36.h>
#include <k36_net.h>

static void hex(const uint8_t d[32], char out[65]) {
    for (int i = 0; i < 32; i++) sprintf(out + 2 * i, "%02x", d[i]);
}

static struct sockaddr_in addr(const char *host, const char *port) {
    struct addrinfo h = { 0 }, *r;
    h.ai_family = AF_INET;
    h.ai_socktype = SOCK_STREAM;
    int g = getaddrinfo(host, port, &h, &r);
    if (g) { fprintf(stderr, "nettool: %s: %s\n", host, gai_strerror(g)); exit(2); }
    struct sockaddr_in a = *(struct sockaddr_in *)r->ai_addr;
    freeaddrinfo(r);
    return a;
}

static int listener(int port) {
    int s = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = { 0 };
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    if (bind(s, (struct sockaddr *)&a, sizeof a) < 0 || listen(s, 64) < 0) { perror("nettool: listen"); exit(2); }
    return s;
}

static uint8_t pattern(uint64_t i, unsigned seed) { return (uint8_t)((i * 2654435761u + seed) >> 13); }

static int writeall(int fd, const void *b, size_t n) {
    const char *p = b;
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

static int c_sha256(int argc, char **argv) {
    static char buf[65536];
    for (int i = 2; i < argc; i++) {
        int fd = strcmp(argv[i], "-") ? open(argv[i], O_RDONLY) : 0;
        if (fd < 0) { perror(argv[i]); return 1; }
        struct sha256 c;
        sha256_init(&c);
        ssize_t n;
        long long total = 0;
        while ((n = read(fd, buf, sizeof buf)) > 0) { sha256_update(&c, buf, (size_t)n); total += n; }
        uint8_t d[32];
        char h[65];
        sha256_final(&c, d);
        hex(d, h);
        printf("%s  %s %lld\n", h, argv[i], total);
        if (fd) close(fd);
    }
    return 0;
}

static int c_tcpsink(int port, int conns) {
    int ls = listener(port);
    printf("listening %d\n", port);
    fflush(stdout);
    static char buf[65536];
    for (int k = 0; k < conns; k++) {
        int s = accept(ls, NULL, NULL);
        if (s < 0) { perror("accept"); return 1; }
        struct sha256 c;
        sha256_init(&c);
        long long total = 0;
        ssize_t n;
        while ((n = read(s, buf, sizeof buf)) > 0) { sha256_update(&c, buf, (size_t)n); total += n; }
        if (n < 0) printf("read error: %s\n", strerror(errno));
        uint8_t d[32];
        char h[65];
        sha256_final(&c, d);
        hex(d, h);
        printf("RECV %lld %s\n", total, h);
        char reply[128];
        int rl = snprintf(reply, sizeof reply, "OK %lld %s\n", total, h);
        writeall(s, reply, (size_t)rl);
        close(s);
        fflush(stdout);
    }
    return 0;
}

static int c_tcpsrc(const char *host, const char *port, long long n, unsigned seed) {
    struct sockaddr_in a = addr(host, port);
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (connect(s, (struct sockaddr *)&a, sizeof a) < 0) { printf("connect: %s\n", strerror(errno)); return 1; }
    static uint8_t buf[65536];
    struct sha256 c;
    sha256_init(&c);
    long long sent = 0;
    while (sent < n) {
        size_t chunk = n - sent > (long long)sizeof buf ? sizeof buf : (size_t)(n - sent);
        for (size_t i = 0; i < chunk; i++) buf[i] = pattern((uint64_t)(sent + (long long)i), seed);
        sha256_update(&c, buf, chunk);
        if (writeall(s, buf, chunk) < 0) { printf("write: %s\n", strerror(errno)); return 1; }
        sent += (long long)chunk;
    }
    shutdown(s, SHUT_WR);
    char reply[256];
    ssize_t r, got = 0;
    while ((r = read(s, reply + got, sizeof reply - 1 - (size_t)got)) > 0) got += r;
    reply[got > 0 ? got : 0] = 0;
    uint8_t d[32];
    char h[65];
    sha256_final(&c, d);
    hex(d, h);
    printf("REPLY %s", reply);
    printf("SENT %lld %s\n", sent, h);
    close(s);
    return 0;
}

static int udp_bound(int port) {
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a = { 0 };
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    if (bind(s, (struct sockaddr *)&a, sizeof a) < 0) { perror("bind"); exit(2); }
    return s;
}

static int c_udpsink(int port, int count) {
    int s = udp_bound(port);
    static uint8_t buf[65536];
    printf("listening %d\n", port);
    fflush(stdout);
    for (int k = 0; count <= 0 || k < count; k++) {
        struct sockaddr_in f;
        socklen_t fl = sizeof f;
        ssize_t n = recvfrom(s, buf, sizeof buf, 0, (struct sockaddr *)&f, &fl);
        if (n < 0) { perror("recvfrom"); return 1; }
        uint8_t d[32];
        char h[65];
        sha256(buf, (size_t)n, d);
        hex(d, h);
        printf("UDP %zd %s from %s:%u\n", n, h, inet_ntoa(f.sin_addr), ntohs(f.sin_port));
        fflush(stdout);
    }
    return 0;
}

static int c_udpecho(int port) {
    int s = udp_bound(port);
    static uint8_t buf[65536];
    printf("echoing %d\n", port);
    fflush(stdout);
    for (;;) {
        struct sockaddr_in f;
        socklen_t fl = sizeof f;
        ssize_t n = recvfrom(s, buf, sizeof buf, 0, (struct sockaddr *)&f, &fl);
        if (n < 0) continue;
        sendto(s, buf, (size_t)n, 0, (struct sockaddr *)&f, fl);
    }
    return 0;
}

static int c_udpping(const char *host, const char *port, int count, int size) {
    struct sockaddr_in a = addr(host, port);
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    connect(s, (struct sockaddr *)&a, sizeof a);
    struct timeval tv = { 2, 0 };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    uint8_t *b = malloc((size_t)size + 16), *r = malloc((size_t)size + 16);
    int ok = 0, lost = 0;
    for (int k = 0; k < count; k++) {
        for (int i = 0; i < size; i++) b[i] = pattern((uint64_t)i, (unsigned)k);
        memcpy(b, &k, size >= 4 ? 4 : 0);
        if (send(s, b, (size_t)size, 0) != size) { printf("send: %s\n", strerror(errno)); return 1; }
        for (;;) {
            ssize_t n = recv(s, r, (size_t)size + 16, 0);
            if (n < 0) { lost++; break; }
            if (n == size && !memcmp(r, b, (size_t)size)) { ok++; break; }
            if (n >= 4 && memcmp(r, &k, 4)) continue;    /* a late echo of an earlier one */
            printf("bad echo %zd bytes\n", n);
            return 1;
        }
    }
    printf("UDPPING ok=%d lost=%d\n", ok, lost);
    return ok >= count * 9 / 10 ? 0 : 1;
}

static const char *ename(int e) {
    static char b[32];
    switch (e) {
    case 0: return "OK";
    case ECONNREFUSED: return "ECONNREFUSED";
    case ETIMEDOUT: return "ETIMEDOUT";
    case ENETUNREACH: return "ENETUNREACH";
    case EHOSTUNREACH: return "EHOSTUNREACH";
    case EADDRINUSE: return "EADDRINUSE";
    case EACCES: return "EACCES";
    case EPERM: return "EPERM";
    case EINPROGRESS: return "EINPROGRESS";
    case EINTR: return "EINTR";
    case EPIPE: return "EPIPE";
    case ECONNRESET: return "ECONNRESET";
    default: snprintf(b, sizeof b, "errno%d", e); return b;
    }
}

static int c_connect(const char *host, const char *port, int syncnt) {
    struct sockaddr_in a = addr(host, port);
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (syncnt) setsockopt(s, IPPROTO_TCP, 7 /* TCP_SYNCNT */, &syncnt, sizeof syncnt);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int r = connect(s, (struct sockaddr *)&a, sizeof a);
    int e = r < 0 ? errno : 0;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    long ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
    printf("CONNECT %s %ldms\n", ename(e), ms);
    return 0;
}

static int c_hold(const char *host, const char *port, int unread) {
    struct sockaddr_in a = addr(host, port);
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (connect(s, (struct sockaddr *)&a, sizeof a) < 0) { printf("connect: %s\n", strerror(errno)); return 1; }
    printf("HOLDING pid %d\n", getpid());
    fflush(stdout);
    char b[16];
    if (!unread) { while (read(s, b, sizeof b) > 0) {} }
    for (;;) pause();
}

/* N connected pairs; write to a few, check that exactly those poll readable, then select. */
static int c_pollmany(int n) {
    int port = 0;
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { 0 };
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(ls, (struct sockaddr *)&a, sizeof a);
    listen(ls, n);
    socklen_t l = sizeof a;
    getsockname(ls, (struct sockaddr *)&a, &l);
    port = ntohs(a.sin_port);
    (void)port;
    int *c = malloc(sizeof(int) * (size_t)n), *s = malloc(sizeof(int) * (size_t)n);
    for (int i = 0; i < n; i++) {
        c[i] = socket(AF_INET, SOCK_STREAM, 0);
        if (connect(c[i], (struct sockaddr *)&a, sizeof a) < 0) { printf("connect %d: %s\n", i, strerror(errno)); return 1; }
        s[i] = accept(ls, NULL, NULL);
        if (s[i] < 0) { printf("accept %d: %s\n", i, strerror(errno)); return 1; }
    }
    struct pollfd *p = calloc((size_t)n, sizeof *p);
    int errors = 0;
    for (int round = 0; round < 5; round++) {
        for (int i = 0; i < n; i++) if ((i * 7 + round) % 5 == 0) write(c[i], "x", 1);
        usleep(50000);
        for (int i = 0; i < n; i++) { p[i].fd = s[i]; p[i].events = POLLIN; p[i].revents = 0; }
        int r = poll(p, (nfds_t)n, 1000);
        int want = 0;
        for (int i = 0; i < n; i++) {
            int exp = (i * 7 + round) % 5 == 0;
            want += exp;
            if (!!(p[i].revents & POLLIN) != exp) errors++;
        }
        if (r != want) errors++;
        fd_set rs;
        FD_ZERO(&rs);
        int maxfd = 0;
        for (int i = 0; i < n; i++) { FD_SET(s[i], &rs); if (s[i] > maxfd) maxfd = s[i]; }
        struct timeval tv = { 1, 0 };
        int sr = maxfd < FD_SETSIZE ? select(maxfd + 1, &rs, NULL, NULL, &tv) : want;
        if (sr != want) errors++;
        char b;
        for (int i = 0; i < n; i++) if ((i * 7 + round) % 5 == 0) read(s[i], &b, 1);
    }
    /* close half of the clients: their peers must report POLLIN (EOF) */
    for (int i = 0; i < n; i += 2) close(c[i]);
    usleep(100000);
    for (int i = 0; i < n; i++) { p[i].fd = s[i]; p[i].events = POLLIN; p[i].revents = 0; }
    int r = poll(p, (nfds_t)n, 1000);
    if (r != (n + 1) / 2) errors++;
    for (int i = 0; i < n; i++) { close(s[i]); if (i % 2) close(c[i]); }
    close(ls);
    printf("POLLMANY n=%d errors=%d\n", n, errors);
    return errors != 0;
}

static int pair(int *cli, int *srv) {
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { 0 };
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(ls, (struct sockaddr *)&a, sizeof a);
    listen(ls, 1);
    socklen_t l = sizeof a;
    getsockname(ls, (struct sockaddr *)&a, &l);
    *cli = socket(AF_INET, SOCK_STREAM, 0);
    if (connect(*cli, (struct sockaddr *)&a, sizeof a) < 0) return -1;
    *srv = accept(ls, NULL, NULL);
    close(ls);
    return *srv < 0 ? -1 : 0;
}

/* One description shared by parent and child: EOF reaches the peer only after the LAST
 * close, in either order; both can write in between. */
static int c_forkclose(void) {
    int errors = 0;
    for (int order = 0; order < 2; order++) {
        int c, s;
        if (pair(&c, &s) < 0) { printf("pair: %s\n", strerror(errno)); return 1; }
        int sync[2];
        pipe(sync);
        pid_t pid = fork();
        if (pid == 0) {
            char x;
            close(sync[1]);
            if (order == 0) { read(sync[0], &x, 1); write(c, "child", 5); close(c); _exit(0); }
            write(c, "child", 5);
            close(c);                               /* child first */
            _exit(0);
        }
        close(sync[0]);
        char buf[16];
        if (order == 0) {
            write(c, "parent", 6);
            close(c);                               /* parent first: no EOF yet */
            usleep(100000);
            struct pollfd p = { s, POLLIN, 0 };
            ssize_t n = read(s, buf, 6);
            if (n != 6 || memcmp(buf, "parent", 6)) errors++;
            if (poll(&p, 1, 100) != 0) errors++;    /* nothing more, and no EOF */
            write(sync[1], "g", 1);
            waitpid(pid, NULL, 0);
            n = read(s, buf, 5);
            if (n != 5 || memcmp(buf, "child", 5)) errors++;
            if (read(s, buf, 1) != 0) errors++;     /* EOF after the last close */
        } else {
            waitpid(pid, NULL, 0);
            ssize_t n = read(s, buf, 5);
            if (n != 5 || memcmp(buf, "child", 5)) errors++;
            struct pollfd p = { s, POLLIN, 0 };
            if (poll(&p, 1, 100) != 0) errors++;    /* parent still holds it */
            write(c, "parent", 6);
            close(c);
            n = read(s, buf, 6);
            if (n != 6 || memcmp(buf, "parent", 6)) errors++;
            if (read(s, buf, 1) != 0) errors++;
        }
        close(s);
        close(sync[1]);
    }
    /* dup + close of one copy keeps the connection */
    int c, s;
    pair(&c, &s);
    int d = dup(c);
    close(c);
    write(d, "dup", 3);
    char b[4];
    if (read(s, b, 3) != 3) errors++;
    close(d);
    if (read(s, b, 1) != 0) errors++;
    close(s);
    printf("FORKCLOSE errors=%d\n", errors);
    return errors != 0;
}

static int c_stress(int n, int par) {
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { 0 };
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(ls, (struct sockaddr *)&a, sizeof a);
    listen(ls, 128);
    socklen_t l = sizeof a;
    getsockname(ls, (struct sockaddr *)&a, &l);
    pid_t srv = fork();
    if (srv == 0) {                                  /* echo server */
        for (;;) {
            int s = accept(ls, NULL, NULL);
            if (s < 0) continue;
            char buf[1024];
            ssize_t got = 0, r;
            while (got < 1024 && (r = read(s, buf + got, (size_t)(1024 - got))) > 0) got += r;
            writeall(s, buf, (size_t)got);
            close(s);
        }
    }
    close(ls);
    int bad = 0, done = 0;
    int *fds = malloc(sizeof(int) * (size_t)par);
    while (done < n) {
        int k = n - done < par ? n - done : par;
        for (int i = 0; i < k; i++) {
            fds[i] = socket(AF_INET, SOCK_STREAM, 0);
            if (connect(fds[i], (struct sockaddr *)&a, sizeof a) < 0) { bad++; close(fds[i]); fds[i] = -1; continue; }
            char buf[1024];
            for (int j = 0; j < 1024; j++) buf[j] = (char)pattern((uint64_t)j, (unsigned)(done + i));
            writeall(fds[i], buf, sizeof buf);
        }
        for (int i = 0; i < k; i++) {
            if (fds[i] < 0) continue;
            char buf[1024];
            ssize_t got = 0, r;
            while (got < 1024 && (r = read(fds[i], buf + got, (size_t)(1024 - got))) > 0) got += r;
            for (int j = 0; j < 1024 && got == 1024; j++) if (buf[j] != (char)pattern((uint64_t)j, (unsigned)(done + i))) { got = -1; break; }
            if (got != 1024) bad++;
            close(fds[i]);
        }
        done += k;
    }
    kill(srv, SIGKILL);
    waitpid(srv, NULL, 0);
    printf("STRESS n=%d bad=%d\n", n, bad);
    return bad != 0;
}

static long info_value(const char *text, const char *key) {
    size_t kl = strlen(key);
    for (const char *p = text; p && *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : NULL)
        if (!strncmp(p, key, kl) && (p[kl] == ' ' || p[kl] == ':')) return atol(p + kl + 1 + (p[kl] == ':'));
    return -1;
}

static int c_counts(void) {
    static char t[16384], m[1024];
    if (k36_netinfo(K36_NET_STATS, t, sizeof t) < 0) { perror("k36_netinfo"); return 1; }
    long memfree = -1;
    if (k36_kinfo(4, m, sizeof m) >= 0) memfree = info_value(m, "MemFree");
    printf("COUNTS sockets=%ld tcbs=%ld timewait=%ld pkts=%ld sockbuf=%ld memfree_kb=%ld\n",
           info_value(t, "sockets"), info_value(t, "tcbs"), info_value(t, "tcp_timewait"),
           info_value(t, "pkts_live"), info_value(t, "sockbuf_bytes"), memfree);
    return 0;
}

static int c_perms(void) {
    int errors = 0;
    errno = 0;
    int r = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
    printf("raw socket: %s\n", r < 0 ? ename(errno) : "allowed");
    if (r >= 0 || errno != EPERM) errors++;
    int s = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { 0 };
    a.sin_family = AF_INET;
    a.sin_port = htons(80);
    r = bind(s, (struct sockaddr *)&a, sizeof a);
    printf("bind port 80: %s\n", r < 0 ? ename(errno) : "allowed");
    if (r == 0 || errno != EACCES) errors++;
    close(s);
    s = socket(AF_INET, SOCK_STREAM, 0);
    a.sin_port = htons(8080);
    r = bind(s, (struct sockaddr *)&a, sizeof a);
    printf("bind port 8080: %s\n", r < 0 ? ename(errno) : "OK");
    if (r < 0) errors++;
    struct ifreq ifr = { 0 };
    strcpy(ifr.ifr_name, "lo");
    r = ioctl(s, SIOCGIFFLAGS, &ifr);
    printf("SIOCGIFFLAGS: %s\n", r < 0 ? ename(errno) : "OK");
    if (r < 0) errors++;
    r = ioctl(s, SIOCSIFFLAGS, &ifr);
    printf("SIOCSIFFLAGS: %s\n", r < 0 ? ename(errno) : "allowed");
    if (r == 0 || errno != EPERM) errors++;
    printf("PERMS errors=%d\n", errors);
    return errors != 0;
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc < 2) goto usage;
    const char *c = argv[1];
    if (!strcmp(c, "sha256")) return c_sha256(argc, argv);
    if (!strcmp(c, "tcpsink") && argc >= 3) return c_tcpsink(atoi(argv[2]), argc > 3 ? atoi(argv[3]) : 1);
    if (!strcmp(c, "tcpsrc") && argc >= 5) return c_tcpsrc(argv[2], argv[3], atoll(argv[4]), argc > 5 ? (unsigned)atoi(argv[5]) : 1);
    if (!strcmp(c, "udpsink") && argc >= 3) return c_udpsink(atoi(argv[2]), argc > 3 ? atoi(argv[3]) : 0);
    if (!strcmp(c, "udpecho") && argc >= 3) return c_udpecho(atoi(argv[2]));
    if (!strcmp(c, "udpping") && argc >= 6) return c_udpping(argv[2], argv[3], atoi(argv[4]), atoi(argv[5]));
    if (!strcmp(c, "connect") && argc >= 4) return c_connect(argv[2], argv[3], argc > 4 ? atoi(argv[4]) : 0);
    if (!strcmp(c, "hold") && argc >= 4) return c_hold(argv[2], argv[3], argc > 4);
    if (!strcmp(c, "pollmany") && argc >= 3) return c_pollmany(atoi(argv[2]));
    if (!strcmp(c, "forkclose")) return c_forkclose();
    if (!strcmp(c, "stress") && argc >= 3) return c_stress(atoi(argv[2]), argc > 3 ? atoi(argv[3]) : 1);
    if (!strcmp(c, "counts")) return c_counts();
    if (!strcmp(c, "perms")) return c_perms();
usage:
    fprintf(stderr, "usage: see the comment at the top of user/tests/net/nettool.c\n");
    return 2;
}
