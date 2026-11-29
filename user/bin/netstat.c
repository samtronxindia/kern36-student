/* netstat - network connections, routes, interface counters, protocol statistics.
 *
 *   netstat [-t] [-u] [-w] [-a | -l] [-n] [-p]   sockets (default: TCP and UDP, not listening)
 *   netstat -r                                   routing table
 *   netstat -i                                   interface counters
 *   netstat -s                                   protocol statistics and live object counts
 *
 * Reads k36_netinfo(2); -n is accepted (names are never looked up anyway). Owned by
 * networking. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <k36_net.h>

static char *dump(int what) {
    long n = k36_netinfo(what, NULL, 0);
    if (n < 0) { perror("netstat: k36_netinfo (not kern36?)"); exit(1); }
    char *t = malloc((size_t)n + 1);
    if (!t || k36_netinfo(what, t, (size_t)n + 1) < 0) { perror("netstat"); exit(1); }
    return t;
}

int main(int argc, char **argv) {
    int tcp = 0, udp = 0, raw = 0, all = 0, listening = 0, routes = 0, ifaces = 0, stats = 0, pids = 0;
    int c;
    while ((c = getopt(argc, argv, "tuwalnprisA")) != -1) {
        switch (c) {
        case 't': tcp = 1; break;
        case 'u': udp = 1; break;
        case 'w': raw = 1; break;
        case 'a': all = 1; break;
        case 'l': listening = 1; break;
        case 'n': break;
        case 'p': pids = 1; break;
        case 'r': routes = 1; break;
        case 'i': ifaces = 1; break;
        case 's': stats = 1; break;
        default:
            fprintf(stderr, "usage: netstat [-tuwalnp] | -r | -i | -s\n");
            return 2;
        }
    }
    if (routes) { execlp("route", "route", "-n", (char *)NULL); perror("netstat: route"); return 1; }
    if (stats) {
        char *t = dump(K36_NET_STATS);
        for (char *l = strtok(t, "\n"); l; l = strtok(NULL, "\n")) {
            char *sp = strchr(l, ' ');
            if (sp) { *sp = 0; printf("%-20s %s\n", l, sp + 1); }
        }
        return 0;
    }
    if (ifaces) {
        char *t = dump(K36_NET_IFACES);
        printf("Kernel Interface table\n%-8s %6s %10s %8s %8s %10s %8s %8s %-6s\n", "Iface", "MTU",
               "RX-OK", "RX-ERR", "RX-DRP", "TX-OK", "TX-ERR", "TX-DRP", "IRQ");
        for (char *l = strtok(t, "\n"); l; l = strtok(NULL, "\n")) {
            if (l[0] == '#') continue;
            char n[16], fl[16], mtu[16], mac[32], a[20], m[20], b[20], rxp[24], rxb[24], rxe[24], rxd[24],
                 txp[24], txb[24], txe[24], txd[24], irq[16];
            char idx[8];
            if (sscanf(l, "%15s %7s %15s %15s %31s %19s %19s %19s %23s %23s %23s %23s %23s %23s %23s %23s %15s",
                       n, idx, fl, mtu, mac, a, m, b, rxp, rxb, rxe, rxd, txp, txb, txe, txd, irq) != 17) continue;
            printf("%-8s %6s %10s %8s %8s %10s %8s %8s %-6s\n", n, mtu, rxp, rxe, rxd, txp, txe, txd, irq);
        }
        return 0;
    }
    if (!tcp && !udp && !raw) tcp = udp = 1;
    char *t = dump(K36_NET_SOCKETS);
    printf("Active Internet connections (%s)\n", all ? "servers and established" : listening ? "only servers" : "w/o servers");
    printf("%-6s %6s %6s %-22s %-22s %-12s%s\n", "Proto", "Recv-Q", "Send-Q", "Local Address", "Foreign Address",
           "State", pids ? " PID" : "");
    for (char *l = strtok(t, "\n"); l; l = strtok(NULL, "\n")) {
        if (l[0] == '#') continue;
        char proto[8], la[32], ra[32], st[16];
        unsigned rq, sq;
        int pid;
        if (sscanf(l, "%7s %31s %31s %15s %u %u %d", proto, la, ra, st, &rq, &sq, &pid) != 7) continue;
        int is_tcp = !strcmp(proto, "tcp"), is_udp = !strcmp(proto, "udp");
        if ((is_tcp && !tcp) || (is_udp && !udp) || (!is_tcp && !is_udp && !raw)) continue;
        int is_listen = !strcmp(st, "LISTEN") || (!is_tcp && strcmp(st, "CONNECTED"));
        if (!all && (listening != is_listen)) continue;
        if (!strcmp(ra, "0.0.0.0:0")) strcpy(ra, "0.0.0.0:*");
        if (!is_tcp) strcpy(st, strcmp(st, "CONNECTED") ? "" : "ESTABLISHED");
        printf("%-6s %6u %6u %-22s %-22s %-12s", proto, rq, sq, la, ra, st);
        if (pids) { if (pid) printf(" %d", pid); else printf(" -"); }
        printf("\n");
    }
    return 0;
}
