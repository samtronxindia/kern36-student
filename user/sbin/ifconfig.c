/* ifconfig - show or configure network interfaces (the classic net-tools syntax).
 *
 *   ifconfig [-a]                         all interfaces
 *   ifconfig IFACE                        one interface
 *   ifconfig IFACE [ADDR] [netmask MASK] [broadcast ADDR] [mtu N] [up|down]
 *                  [promisc|-promisc] [allmulti|-allmulti]
 *   ifconfig IFACE ADDR/PREFIX ...        (CIDR form)
 *
 * Reading uses the SIOCG* ioctls and k36_netinfo(K36_NET_IFACES) for the counters and the
 * driver name; changes use SIOCS* and need root. Owned by networking. */
#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>
#include <k36_net.h>

static int sock;

static int ifr(const char *name, unsigned long req, struct ifreq *r) {
    memset(r->ifr_name, 0, IFNAMSIZ);
    strncpy(r->ifr_name, name, IFNAMSIZ - 1);
    return ioctl(sock, req, r);
}

static int get_in(const char *name, unsigned long req, struct in_addr *a) {
    struct ifreq r;
    memset(&r, 0, sizeof r);
    if (ifr(name, req, &r) < 0) return -1;
    *a = ((struct sockaddr_in *)&r.ifr_addr)->sin_addr;
    return 0;
}

static int set_in(const char *name, unsigned long req, const char *text) {
    struct ifreq r;
    memset(&r, 0, sizeof r);
    struct sockaddr_in *s = (struct sockaddr_in *)&r.ifr_addr;
    s->sin_family = AF_INET;
    if (inet_pton(AF_INET, text, &s->sin_addr) != 1) {
        fprintf(stderr, "ifconfig: %s: bad address\n", text);
        exit(1);
    }
    if (ifr(name, req, &r) < 0) {
        fprintf(stderr, "ifconfig: %s: %s\n", name, strerror(errno));
        exit(1);
    }
    return 0;
}

static void human(unsigned long long b, char *out, size_t cap) {
    const char *u[] = { "B", "KiB", "MiB", "GiB", "TiB" };
    int i = 0;
    unsigned long long whole = b, frac = 0;
    while (whole >= 1024 && i < 4) { frac = (whole % 1024) * 10 / 1024; whole /= 1024; i++; }
    snprintf(out, cap, "%llu.%llu %s", whole, frac, u[i]);
}

static void print_flags(unsigned f) {
    static const struct { unsigned bit; const char *n; } t[] = {
        { IFF_UP, "UP" }, { IFF_BROADCAST, "BROADCAST" }, { IFF_LOOPBACK, "LOOPBACK" },
        { IFF_RUNNING, "RUNNING" }, { IFF_NOARP, "NOARP" }, { IFF_PROMISC, "PROMISC" },
        { IFF_ALLMULTI, "ALLMULTI" }, { IFF_MULTICAST, "MULTICAST" } };
    printf("flags=%u<", f & 0xffff);
    int first = 1;
    for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++)
        if (f & t[i].bit) { printf("%s%s", first ? "" : ",", t[i].n); first = 0; }
    printf(">");
}

/* The k36_netinfo line for an interface, split into columns (NULL on Linux). */
static char *info;
static int info_cols(const char *name, char **col, int max) {
    if (!info) return 0;
    static char line[1024];
    const char *p = info;
    while (*p) {
        const char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (*p != '#' && len < sizeof line) {
            memcpy(line, p, len);
            line[len] = 0;
            int n = 0;
            char *s = line;
            while (n < max && s) {
                col[n++] = s;
                s = n < max ? strchr(s, ' ') : NULL;
                if (s) *s++ = 0;
            }
            if (n > 0 && !strcmp(col[0], name)) return n;
        }
        if (!e) break;
        p = e + 1;
    }
    return 0;
}

static void show(const char *name) {
    struct ifreq r;
    memset(&r, 0, sizeof r);
    if (ifr(name, SIOCGIFFLAGS, &r) < 0) {
        fprintf(stderr, "ifconfig: %s: %s\n", name, errno == ENODEV ? "no such interface" : strerror(errno));
        exit(1);
    }
    unsigned flags = (unsigned short)r.ifr_flags;
    ifr(name, SIOCGIFMTU, &r);
    int mtu = r.ifr_mtu;
    printf("%s: ", name);
    print_flags(flags);
    printf("  mtu %d\n", mtu);
    struct in_addr a, m, b;
    char s1[16], s2[16], s3[16];
    if (get_in(name, SIOCGIFADDR, &a) == 0) {
        get_in(name, SIOCGIFNETMASK, &m);
        printf("        inet %s  netmask %s", inet_ntop(AF_INET, &a, s1, 16), inet_ntop(AF_INET, &m, s2, 16));
        if ((flags & IFF_BROADCAST) && get_in(name, SIOCGIFBRDADDR, &b) == 0)
            printf("  broadcast %s", inet_ntop(AF_INET, &b, s3, 16));
        printf("\n");
    }
    memset(&r, 0, sizeof r);
    if (ifr(name, SIOCGIFHWADDR, &r) == 0) {
        const unsigned char *h = (const unsigned char *)r.ifr_hwaddr.sa_data;
        if (r.ifr_hwaddr.sa_family == 772) printf("        loop  txqueuelen 1000  (Local Loopback)\n");
        else printf("        ether %02x:%02x:%02x:%02x:%02x:%02x  (Ethernet)\n", h[0], h[1], h[2], h[3], h[4], h[5]);
    }
    char *c[18];
    int n = info_cols(name, c, 18);
    if (n == 18) {
        char hb[32];
        human(strtoull(c[9], 0, 10), hb, sizeof hb);
        printf("        RX packets %s  bytes %s (%s)\n", c[8], c[9], hb);
        printf("        RX errors %s  dropped %s\n", c[10], c[11]);
        human(strtoull(c[13], 0, 10), hb, sizeof hb);
        printf("        TX packets %s  bytes %s (%s)\n", c[12], c[13], hb);
        printf("        TX errors %s  dropped %s\n", c[14], c[15]);
        printf("        driver %s  interrupts %s\n", c[17], c[16]);
    }
    printf("\n");
}

static void load_info(void) {
    long n = k36_netinfo(K36_NET_IFACES, NULL, 0);
    if (n < 0) return;
    info = malloc((size_t)n + 256);
    if (info && k36_netinfo(K36_NET_IFACES, info, (size_t)n + 256) < 0) { free(info); info = NULL; }
}

int main(int argc, char **argv) {
    sock = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (sock < 0) { perror("ifconfig: socket"); return 1; }
    load_info();
    int all = argc > 1 && !strcmp(argv[1], "-a");
    if (argc == 1 || all) {
        for (unsigned i = 1; i < 32; i++) {
            char name[IF_NAMESIZE];
            if (!if_indextoname(i, name)) break;
            struct ifreq r;
            memset(&r, 0, sizeof r);
            if (ifr(name, SIOCGIFFLAGS, &r) == 0 && !all && !(r.ifr_flags & IFF_UP)) continue;
            show(name);
        }
        return 0;
    }
    const char *name = argv[1];
    if (argc == 2) { show(name); return 0; }
    int i = 2;
    struct ifreq r;
    memset(&r, 0, sizeof r);
    if (ifr(name, SIOCGIFFLAGS, &r) < 0) {
        fprintf(stderr, "ifconfig: %s: %s\n", name, errno == ENODEV ? "no such interface" : strerror(errno));
        return 1;
    }
    /* an address (maybe a.b.c.d/len) first */
    if (argv[i][0] >= '0' && argv[i][0] <= '9') {
        char addr[64];
        snprintf(addr, sizeof addr, "%s", argv[i]);
        char *slash = strchr(addr, '/');
        int prefix = -1;
        if (slash) { *slash = 0; prefix = atoi(slash + 1); }
        set_in(name, SIOCSIFADDR, addr);
        if (prefix >= 0 && prefix <= 32) {
            struct in_addr m = { htonl(prefix ? 0xffffffffu << (32 - prefix) : 0) };
            char ms[16];
            set_in(name, SIOCSIFNETMASK, inet_ntop(AF_INET, &m, ms, sizeof ms));
        }
        i++;
    }
    for (; i < argc; i++) {
        const char *w = argv[i];
        int need = !strcmp(w, "netmask") || !strcmp(w, "broadcast") || !strcmp(w, "mtu");
        if (need && i + 1 >= argc) { fprintf(stderr, "ifconfig: %s needs a value\n", w); return 1; }
        if (!strcmp(w, "netmask")) set_in(name, SIOCSIFNETMASK, argv[++i]);
        else if (!strcmp(w, "broadcast")) set_in(name, SIOCSIFBRDADDR, argv[++i]);
        else if (!strcmp(w, "mtu")) {
            memset(&r, 0, sizeof r);
            r.ifr_mtu = atoi(argv[++i]);
            if (ifr(name, SIOCSIFMTU, &r) < 0) { fprintf(stderr, "ifconfig: mtu: %s\n", strerror(errno)); return 1; }
        } else {
            unsigned set = 0, clr = 0;
            if (!strcmp(w, "up")) set = IFF_UP;
            else if (!strcmp(w, "down")) clr = IFF_UP;
            else if (!strcmp(w, "promisc")) set = IFF_PROMISC;
            else if (!strcmp(w, "-promisc")) clr = IFF_PROMISC;
            else if (!strcmp(w, "allmulti")) set = IFF_ALLMULTI;
            else if (!strcmp(w, "-allmulti")) clr = IFF_ALLMULTI;
            else { fprintf(stderr, "ifconfig: unknown option '%s'\n", w); return 1; }
            memset(&r, 0, sizeof r);
            ifr(name, SIOCGIFFLAGS, &r);
            r.ifr_flags = (short)((r.ifr_flags | set) & ~clr);
            if (ifr(name, SIOCSIFFLAGS, &r) < 0) { fprintf(stderr, "ifconfig: %s: %s\n", name, strerror(errno)); return 1; }
        }
    }
    return 0;
}
