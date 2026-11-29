/* arp - show the ARP cache (neighbour table): arp [-n]. Reads k36_netinfo(K36_NET_ARP).
 * -n (show numeric addresses) is accepted for habit: addresses are never resolved to names.
 * Anything else is a usage error. Owned by networking. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <k36_net.h>

int main(int argc, char **argv) {
    int c;
    while ((c = getopt(argc, argv, "n")) != -1) {
        if (c != 'n') { fprintf(stderr, "usage: arp [-n]\n"); return 2; }
    }
    if (optind != argc) { fprintf(stderr, "usage: arp [-n]\n"); return 2; }
    long n = k36_netinfo(K36_NET_ARP, NULL, 0);
    if (n < 0) { perror("arp: k36_netinfo"); return 1; }
    char *t = malloc((size_t)n + 1);
    if (!t || k36_netinfo(K36_NET_ARP, t, (size_t)n + 1) < 0) { perror("arp"); return 1; }
    printf("%-16s %-18s %-11s %-6s %s\n", "Address", "HWaddress", "State", "Iface", "Expires");
    for (char *l = strtok(t, "\n"); l; l = strtok(NULL, "\n")) {
        if (l[0] == '#') continue;
        char ip[20], mac[24], st[16], ifn[16];
        unsigned long ms;
        if (sscanf(l, "%19s %23s %15s %15s %lu", ip, mac, st, ifn, &ms) != 5) continue;
        printf("%-16s %-18s %-11s %-6s %lus\n", ip, strcmp(st, "incomplete") ? mac : "(incomplete)", st, ifn, ms / 1000);
    }
    return 0;
}
