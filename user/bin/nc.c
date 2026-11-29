/* nc - netcat: connect to or listen on a TCP or UDP port and copy standard input to the
 * network and the network to standard output.
 *
 *   nc [-u] [-v] [-n] [-w SECS] [-s ADDR] [-p PORT] HOST PORT      connect
 *   nc -l [-u] [-k] [-v] [-s ADDR] [-p] PORT                       listen
 *   nc -z [-v] [-w SECS] HOST PORT[-PORT]                          port scan (TCP connect)
 *
 * TCP: when standard input reaches end of file nc half-closes the connection
 * (shutdown(SHUT_WR): the peer sees EOF) and keeps printing what arrives until the peer
 * closes too; -q SECS quits that many seconds after stdin's EOF instead of waiting.
 * UDP: each read of standard input is one datagram; in listen mode the first datagram fixes
 * the peer. -w SECS: connect timeout and idle timeout. -k: keep listening for the next
 * connection after one ends (TCP). Exit status 0 on success, 1 on errors.
 * Owned by networking. */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static int verbose, udp, timeout_s = -1, quit_after = -1;

static void vlog(const char *fmt, const char *a, const char *b) {
    if (verbose) { fprintf(stderr, fmt, a, b); fputc('\n', stderr); }
}

static int resolve(const char *host, const char *port, struct sockaddr_in *out) {
    struct addrinfo hints = { 0 }, *ai;
    hints.ai_family = AF_INET;
    hints.ai_socktype = udp ? SOCK_DGRAM : SOCK_STREAM;
    if (!host) hints.ai_flags = AI_PASSIVE;
    int g = getaddrinfo(host, port, &hints, &ai);
    if (g) { fprintf(stderr, "nc: %s: %s\n", host ? host : port, gai_strerror(g)); return -1; }
    *out = *(struct sockaddr_in *)ai->ai_addr;
    freeaddrinfo(ai);
    return 0;
}

static int write_all(int fd, const char *b, ssize_t n) {
    while (n > 0) {
        ssize_t w = write(fd, b, (size_t)n);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        b += w;
        n -= w;
    }
    return 0;
}

/* Copy both ways until the network side is done. */
static int pump(int s, struct sockaddr_in *peer) {
    char buf[65536];
    int stdin_open = 1, net_open = 1, rc = 0;
    struct timespec eof_at = { 0, 0 };
    while (net_open) {
        struct pollfd p[2] = { { s, POLLIN, 0 }, { 0, stdin_open ? POLLIN : 0, 0 } };
        int to = timeout_s > 0 ? timeout_s * 1000 : -1;
        if (!stdin_open && quit_after >= 0) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            long left = quit_after * 1000L - ((now.tv_sec - eof_at.tv_sec) * 1000L + (now.tv_nsec - eof_at.tv_nsec) / 1000000);
            if (left <= 0) break;
            if (to < 0 || left < to) to = (int)left;
        }
        int r = poll(p, stdin_open ? 2 : 1, to);
        if (r < 0) { if (errno == EINTR) continue; perror("nc: poll"); return 1; }
        if (r == 0) { if (!stdin_open && quit_after >= 0) break; vlog("nc: idle timeout%s%s", "", ""); break; }
        if (p[0].revents) {
            ssize_t n;
            if (udp && peer) {
                struct sockaddr_in from;
                socklen_t fl = sizeof from;
                n = recvfrom(s, buf, sizeof buf, 0, (struct sockaddr *)&from, &fl);
            } else {
                n = read(s, buf, sizeof buf);
            }
            if (n < 0) {
                if (errno == EINTR || errno == EAGAIN) continue;
                fprintf(stderr, "nc: read: %s\n", strerror(errno));
                rc = 1;
                net_open = 0;
            } else if (n == 0 && !udp) {
                net_open = 0;
            } else if (write_all(1, buf, n) < 0) {
                net_open = 0;
                rc = 1;
            }
        }
        if (stdin_open && p[1].revents) {
            ssize_t n = read(0, buf, sizeof buf);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) {
                stdin_open = 0;
                clock_gettime(CLOCK_MONOTONIC, &eof_at);
                if (!udp) shutdown(s, SHUT_WR);          /* half-close: the peer sees EOF */
                else if (quit_after < 0) quit_after = timeout_s > 0 ? timeout_s : 0;
                if (quit_after == 0) break;
            } else if (udp) {
                ssize_t w = peer ? sendto(s, buf, (size_t)n, 0, (struct sockaddr *)peer, sizeof *peer)
                                 : send(s, buf, (size_t)n, 0);
                if (w < 0) fprintf(stderr, "nc: send: %s\n", strerror(errno));
            } else if (write_all(s, buf, n) < 0) {
                fprintf(stderr, "nc: write: %s\n", strerror(errno));
                rc = 1;
                break;
            }
        }
    }
    return rc;
}

/* connect with an optional timeout (non-blocking connect + poll). */
static int dial(struct sockaddr_in *sa, const struct sockaddr_in *src) {
    int s = socket(AF_INET, (udp ? SOCK_DGRAM : SOCK_STREAM) | SOCK_CLOEXEC, 0);
    if (s < 0) { perror("nc: socket"); return -1; }
    if (src && bind(s, (const struct sockaddr *)src, sizeof *src) < 0) { perror("nc: bind"); close(s); return -1; }
    if (timeout_s > 0 && !udp) {
        int fl = fcntl(s, F_GETFL);
        fcntl(s, F_SETFL, fl | O_NONBLOCK);
        int r = connect(s, (struct sockaddr *)sa, sizeof *sa);
        if (r < 0 && errno != EINPROGRESS) { close(s); return -1; }
        if (r < 0) {
            struct pollfd p = { s, POLLOUT, 0 };
            r = poll(&p, 1, timeout_s * 1000);
            if (r == 0) { errno = ETIMEDOUT; close(s); return -1; }
            int e = 0;
            socklen_t el = sizeof e;
            getsockopt(s, SOL_SOCKET, SO_ERROR, &e, &el);
            if (e) { errno = e; close(s); return -1; }
        }
        fcntl(s, F_SETFL, fl);
        return s;
    }
    if (connect(s, (struct sockaddr *)sa, sizeof *sa) < 0) { int e = errno; close(s); errno = e; return -1; }
    return s;
}

int main(int argc, char **argv) {
    int listen_mode = 0, keep = 0, scan = 0, c;
    const char *src_addr = NULL, *src_port = NULL;
    while ((c = getopt(argc, argv, "lukvnzw:s:p:q:N")) != -1) {
        switch (c) {
        case 'l': listen_mode = 1; break;
        case 'u': udp = 1; break;
        case 'k': keep = 1; break;
        case 'v': verbose = 1; break;
        case 'n': case 'N': break;
        case 'z': scan = 1; break;
        case 'w': timeout_s = atoi(optarg); break;
        case 'q': quit_after = atoi(optarg); break;
        case 's': src_addr = optarg; break;
        case 'p': src_port = optarg; break;
        default:
        usage:
            fprintf(stderr, "usage: nc [-uvnz] [-w secs] [-q secs] [-s addr] [-p port] host port\n"
                            "       nc -l [-uk] [-s addr] [-p] port\n");
            return 1;
        }
    }
    signal(SIGPIPE, SIG_IGN);
    if (listen_mode) {
        const char *port = src_port;
        if (!port && optind < argc) port = argv[optind++];
        if (!port || optind != argc) goto usage;
        struct sockaddr_in me;
        if (resolve(src_addr, port, &me) < 0) return 1;
        int ls = socket(AF_INET, (udp ? SOCK_DGRAM : SOCK_STREAM) | SOCK_CLOEXEC, 0);
        if (ls < 0) { perror("nc: socket"); return 1; }
        int one = 1;
        setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        if (bind(ls, (struct sockaddr *)&me, sizeof me) < 0) { fprintf(stderr, "nc: bind port %s: %s\n", port, strerror(errno)); return 1; }
        if (udp) {
            /* wait for the first datagram, then talk to its sender */
            char buf[65536];
            struct sockaddr_in from;
            socklen_t fl = sizeof from;
            ssize_t n = recvfrom(ls, buf, sizeof buf, 0, (struct sockaddr *)&from, &fl);
            if (n < 0) { perror("nc: recvfrom"); return 1; }
            write_all(1, buf, n);
            if (connect(ls, (struct sockaddr *)&from, sizeof from) < 0) { perror("nc: connect"); return 1; }
            return pump(ls, NULL);
        }
        if (listen(ls, 16) < 0) { perror("nc: listen"); return 1; }
        vlog("nc: listening on port %s%s", port, "");
        int rc;
        do {
            struct sockaddr_in peer;
            socklen_t pl = sizeof peer;
            int s = accept(ls, (struct sockaddr *)&peer, &pl);
            if (s < 0) { if (errno == EINTR) continue; perror("nc: accept"); return 1; }
            char ip[16];
            inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof ip);
            vlog("nc: connection from %s%s", ip, "");
            rc = pump(s, NULL);
            close(s);
        } while (keep);
        return rc;
    }
    if (argc - optind != 2) goto usage;
    const char *host = argv[optind], *port = argv[optind + 1];
    struct sockaddr_in src, *srcp = NULL;
    if (src_addr || src_port) {
        if (resolve(src_addr ? src_addr : "0.0.0.0", src_port ? src_port : "0", &src) < 0) return 1;
        srcp = &src;
    }
    if (scan) {
        int lo, hi, open_count = 0;
        if (sscanf(port, "%d-%d", &lo, &hi) != 2) lo = hi = atoi(port);
        if (timeout_s < 0) timeout_s = 3;
        for (int p = lo; p <= hi; p++) {
            char ps[8];
            snprintf(ps, sizeof ps, "%d", p);
            struct sockaddr_in sa;
            if (resolve(host, ps, &sa) < 0) return 1;
            int s = dial(&sa, srcp);
            if (s >= 0) { open_count++; close(s); if (verbose) fprintf(stderr, "Connection to %s %d port [tcp] succeeded!\n", host, p); }
            else if (verbose) fprintf(stderr, "nc: connect to %s port %d (tcp) failed: %s\n", host, p, strerror(errno));
        }
        return open_count ? 0 : 1;
    }
    struct sockaddr_in sa;
    if (resolve(host, port, &sa) < 0) return 1;
    int s = dial(&sa, srcp);
    if (s < 0) {
        fprintf(stderr, "nc: connect to %s port %s (%s) failed: %s\n", host, port, udp ? "udp" : "tcp", strerror(errno));
        return 1;
    }
    vlog("nc: connected to %s port %s", host, port);
    int rc = pump(s, NULL);
    close(s);
    return rc;
}
