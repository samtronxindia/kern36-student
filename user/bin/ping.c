/* ping - send ICMP echo requests and report the replies (RFC 792).
 *
 *   ping [-c COUNT] [-i SECONDS] [-W SECONDS] [-s SIZE] [-t TTL] [-q] HOST
 *
 * Uses a raw ICMP socket, so it needs root (sudo ping ...), as on Linux before
 * unprivileged ping sockets. Exit status 0 if any reply arrived, 1 if none, 2 on errors.
 * Reports ICMP errors (unreachable, time exceeded) about our probes. Ctrl+C prints the
 * summary. Owned by networking. */
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/ip_icmp.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t interrupted;
static void on_int(int s) { (void)s; interrupted = 1; }

static long long now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000LL + t.tv_nsec / 1000;
}

static uint16_t cksum(const void *d, size_t n) {
    const uint8_t *p = d;
    uint32_t s = 0;
    for (size_t i = 0; i + 1 < n; i += 2) s += (uint32_t)(p[i] << 8 | p[i + 1]);
    if (n & 1) s += (uint32_t)p[n - 1] << 8;
    while (s >> 16) s = (s & 0xffff) + (s >> 16);
    return htons((uint16_t)~s);
}

static void ms(long long us, char *out, size_t cap) {
    snprintf(out, cap, "%lld.%03lld", us / 1000, us % 1000);
}

int main(int argc, char **argv) {
    long count = -1, size = 56, ttl = 0;
    long long interval_ms = 1000, wait_ms = 10000;
    int quiet = 0, c;
    while ((c = getopt(argc, argv, "c:i:W:s:t:q")) != -1) {
        switch (c) {
        case 'c': count = atol(optarg); break;
        case 'i': interval_ms = (long long)(atof(optarg) * 1000); break;
        case 'W': wait_ms = (long long)(atof(optarg) * 1000); break;
        case 's': size = atol(optarg); break;
        case 't': ttl = atol(optarg); break;
        case 'q': quiet = 1; break;
        default: goto usage;
        }
    }
    if (optind != argc - 1 || size < 0 || size > 65507 - 8 || interval_ms < 10) {
    usage:
        fprintf(stderr, "usage: ping [-c count] [-i interval] [-W timeout] [-s size] [-t ttl] [-q] host\n");
        return 2;
    }
    const char *host = argv[optind];
    struct addrinfo hints = { 0 }, *ai;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_RAW;
    hints.ai_protocol = IPPROTO_ICMP;
    int g = getaddrinfo(host, NULL, &hints, &ai);
    if (g) { fprintf(stderr, "ping: %s: %s\n", host, gai_strerror(g)); return 2; }
    struct sockaddr_in to = *(struct sockaddr_in *)ai->ai_addr;
    freeaddrinfo(ai);
    int s = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
    if (s < 0) {
        fprintf(stderr, "ping: socket: %s%s\n", strerror(errno), errno == EPERM ? " (raw sockets need root: sudo ping)" : "");
        return 2;
    }
    if (ttl) setsockopt(s, IPPROTO_IP, IP_TTL, &(int){ (int)ttl }, sizeof(int));
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, &one, sizeof one);
    char ip[16];
    inet_ntop(AF_INET, &to.sin_addr, ip, sizeof ip);
    printf("PING %s (%s) %ld(%ld) bytes of data.\n", host, ip, size, size + 28);
    signal(SIGINT, on_int);
    uint16_t id = (uint16_t)getpid();
    size_t plen = 8 + (size_t)size;
    unsigned char *pkt = calloc(1, plen), buf[65536 + 64];
    long sent = 0, received = 0, errors = 0;
    long long tmin = 0, tmax = 0, tsum = 0, start = now_us(), next = start, last_sent = 0;
    while (!interrupted) {
        long long now = now_us();
        if ((count < 0 || sent < count) && now >= next) {
            struct icmphdr *h = (struct icmphdr *)pkt;
            h->type = ICMP_ECHO;
            h->code = 0;
            h->un.echo.id = htons(id);
            h->un.echo.sequence = htons((uint16_t)(sent + 1));
            h->checksum = 0;
            for (long i = 0; i < size; i++) pkt[8 + i] = (unsigned char)i;
            if (size >= 8) memcpy(pkt + 8, &now, 8);           /* send time in the payload */
            h->checksum = cksum(pkt, plen);
            if (sendto(s, pkt, plen, 0, (struct sockaddr *)&to, sizeof to) < 0) {
                printf("ping: sendto: %s\n", strerror(errno));
                errors++;
            }
            sent++;
            last_sent = now;
            next += interval_ms * 1000;
        }
        if (count >= 0 && sent >= count && (received + errors >= count || now - last_sent >= wait_ms * 1000)) break;
        long long until = (count < 0 || sent < count) ? next : last_sent + wait_ms * 1000;
        long long left = until - now_us();
        if (left < 0) left = 0;
        struct pollfd p = { s, POLLIN, 0 };
        int r = poll(&p, 1, (int)((left + 999) / 1000));
        if (r <= 0) continue;
        struct sockaddr_in from;
        socklen_t fl = sizeof from;
        ssize_t n = recvfrom(s, buf, sizeof buf, 0, (struct sockaddr *)&from, &fl);
        long long t = now_us();
        if (n < 20) continue;
        int hl = (buf[0] & 15) * 4;
        if (n < hl + 8) continue;
        struct icmphdr *h = (struct icmphdr *)(buf + hl);
        char fip[16];
        inet_ntop(AF_INET, &from.sin_addr, fip, sizeof fip);
        if (h->type == ICMP_ECHOREPLY && ntohs(h->un.echo.id) == id) {
            long long st;
            long long rtt = -1;
            if (n - hl - 8 >= 8) { memcpy(&st, buf + hl + 8, 8); rtt = t - st; }
            received++;
            if (rtt >= 0) {
                if (received == 1 || rtt < tmin) tmin = rtt;
                if (rtt > tmax) tmax = rtt;
                tsum += rtt;
            }
            if (!quiet) {
                char rs[32];
                ms(rtt < 0 ? 0 : rtt, rs, sizeof rs);
                printf("%ld bytes from %s: icmp_seq=%u ttl=%u time=%s ms\n", (long)(n - hl), fip,
                       ntohs(h->un.echo.sequence), buf[8], rs);
            }
        } else if (h->type == ICMP_DEST_UNREACH || h->type == ICMP_TIME_EXCEEDED) {
            /* the quoted datagram must be one of ours */
            unsigned char *q = (unsigned char *)h + 8;
            if (n < hl + 8 + 28) continue;
            int qhl = (q[0] & 15) * 4;
            if (n < hl + 8 + qhl + 8) continue;
            struct icmphdr *qh = (struct icmphdr *)(q + qhl);
            if (qh->type != ICMP_ECHO || ntohs(qh->un.echo.id) != id) continue;
            errors++;
            static const char *un[] = { "Network", "Host", "Protocol", "Port" };
            if (h->type == ICMP_TIME_EXCEEDED)
                printf("From %s icmp_seq=%u Time to live exceeded\n", fip, ntohs(qh->un.echo.sequence));
            else
                printf("From %s icmp_seq=%u Destination %s Unreachable\n", fip, ntohs(qh->un.echo.sequence),
                       h->code < 4 ? un[h->code] : "");
        }
    }
    long long total = now_us() - start;
    char a[32], b[32], c2[32], d[32];
    printf("\n--- %s ping statistics ---\n", host);
    printf("%ld packets transmitted, %ld received, ", sent, received);
    if (errors) printf("+%ld errors, ", errors);
    printf("%ld%% packet loss, time %lldms\n", sent ? (sent - received) * 100 / sent : 0, total / 1000);
    if (received) {
        ms(tmin, a, sizeof a);
        ms(tsum / received, b, sizeof b);
        ms(tmax, c2, sizeof c2);
        ms(0, d, sizeof d);
        printf("rtt min/avg/max = %s/%s/%s ms\n", a, b, c2);
    }
    return received ? 0 : 1;
}
