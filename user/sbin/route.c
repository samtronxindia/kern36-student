/* route - show or change the IPv4 routing table (net-tools syntax).
 *
 *   route [-n]                                   print the table
 *   route add default gw GW [dev IFACE]
 *   route add -net NET netmask MASK [gw GW] [dev IFACE] [metric N]
 *   route add -net NET/PREFIX [gw GW] [dev IFACE]
 *   route add -host ADDR [gw GW] [dev IFACE]
 *   route del default | del -net ... | del -host ...
 *
 * Changes use SIOCADDRT/SIOCDELRT (root only); the table is read with
 * k36_netinfo(K36_NET_ROUTES). Owned by networking. */
#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <net/route.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>
#include <k36_net.h>

static void usage(void) {
    fprintf(stderr, "usage: route [-n]\n"
                    "       route add|del default gw GW [dev IFACE]\n"
                    "       route add|del -net NET netmask MASK [gw GW] [dev IFACE] [metric N]\n"
                    "       route add|del -host ADDR [gw GW] [dev IFACE]\n");
    exit(2);
}

static void addr(struct sockaddr *sa, const char *text) {
    struct sockaddr_in *s = (struct sockaddr_in *)sa;
    s->sin_family = AF_INET;
    if (inet_pton(AF_INET, text, &s->sin_addr) != 1) {
        fprintf(stderr, "route: %s: bad address\n", text);
        exit(1);
    }
}

static int show(void) {
    long n = k36_netinfo(K36_NET_ROUTES, NULL, 0);
    if (n < 0) { perror("route: k36_netinfo"); return 1; }
    char *t = malloc((size_t)n + 1);
    if (!t || k36_netinfo(K36_NET_ROUTES, t, (size_t)n + 1) < 0) { perror("route"); return 1; }
    printf("Kernel IP routing table\n");
    printf("%-16s%-16s%-16s%-6s%-7s%s\n", "Destination", "Gateway", "Genmask", "Flags", "Metric", "Iface");
    for (char *line = strtok(t, "\n"); line; line = strtok(NULL, "\n")) {
        if (line[0] == '#') continue;
        char d[32], m[32], g[32], f[8], i[32];
        int metric;
        if (sscanf(line, "%31s %31s %31s %7s %31s %d", d, m, g, f, i, &metric) != 6) continue;
        printf("%-16s%-16s%-16s%-6s%-7d%s\n", d, g, m, f, metric, i);
    }
    free(t);
    return 0;
}

int main(int argc, char **argv) {
    int i = 1;
    if (i < argc && !strcmp(argv[i], "-n")) i++;
    if (i >= argc) return show();
    int add = !strcmp(argv[i], "add");
    if (!add && strcmp(argv[i], "del") && strcmp(argv[i], "delete")) usage();
    i++;
    if (i >= argc) usage();
    struct rtentry rt;
    memset(&rt, 0, sizeof rt);
    addr(&rt.rt_dst, "0.0.0.0");
    addr(&rt.rt_genmask, "0.0.0.0");
    addr(&rt.rt_gateway, "0.0.0.0");
    rt.rt_flags = RTF_UP;
    if (!strcmp(argv[i], "default")) {
        i++;
    } else if (!strcmp(argv[i], "-net") || !strcmp(argv[i], "-host")) {
        int host = argv[i][1] == 'h';
        if (++i >= argc) usage();
        char net[64];
        snprintf(net, sizeof net, "%s", argv[i++]);
        char *slash = strchr(net, '/');
        if (slash) {
            *slash = 0;
            int p = atoi(slash + 1);
            if (p < 0 || p > 32) usage();
            ((struct sockaddr_in *)&rt.rt_genmask)->sin_family = AF_INET;
            ((struct sockaddr_in *)&rt.rt_genmask)->sin_addr.s_addr = htonl(p ? 0xffffffffu << (32 - p) : 0);
        }
        if (!strcmp(net, "default")) strcpy(net, "0.0.0.0");
        addr(&rt.rt_dst, net);
        if (host) rt.rt_flags |= RTF_HOST;
    } else {
        usage();
    }
    char *dev = NULL;
    for (; i < argc; i++) {
        if (i + 1 >= argc) usage();
        if (!strcmp(argv[i], "netmask") || !strcmp(argv[i], "genmask")) addr(&rt.rt_genmask, argv[++i]);
        else if (!strcmp(argv[i], "gw")) { addr(&rt.rt_gateway, argv[++i]); rt.rt_flags |= RTF_GATEWAY; }
        else if (!strcmp(argv[i], "dev")) dev = argv[++i];
        else if (!strcmp(argv[i], "metric")) rt.rt_metric = (short)(atoi(argv[++i]) + 1);
        else usage();
    }
    rt.rt_dev = dev;
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (s < 0) { perror("route: socket"); return 1; }
    if (ioctl(s, add ? SIOCADDRT : SIOCDELRT, &rt) < 0) {
        fprintf(stderr, "route: %s: %s\n", add ? "SIOCADDRT" : "SIOCDELRT",
                errno == ESRCH ? "No such process (no such route)" : strerror(errno));
        return 1;
    }
    return 0;
}
