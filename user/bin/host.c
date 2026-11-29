/* host - DNS lookup: host NAME prints the CNAME chain and the IPv4 addresses, using the
 * C library's resolver (/etc/hosts, then the servers in /etc/resolv.conf). host ADDR
 * looks the address up in /etc/hosts only (no PTR queries).
 *
 *   host [-v] NAME|ADDR
 *
 * Exit status 0 if found, 1 if not. Owned by networking. */
#include <arpa/inet.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

/* Is NAME one of the names on a line of the hosts file? The several names on such a line are
 * names for one address, not a CNAME chain, so they must not be printed as "is an alias for". */
static int in_hosts_file(const char *name) {
    const char *path = getenv("K36_HOSTS");     /* the same test hook the resolver honours */
    FILE *f = fopen(path && *path ? path : "/etc/hosts", "r");
    char line[1024];
    int found = 0;
    if (!f) return 0;
    while (!found && fgets(line, sizeof line, f)) {
        char *hash = strchr(line, '#');
        if (hash) *hash = 0;
        strtok(line, " \t\r\n");                /* the address */
        for (char *n; (n = strtok(NULL, " \t\r\n")); )
            if (!strcasecmp(n, name)) found = 1;
    }
    fclose(f);
    return found;
}

int main(int argc, char **argv) {
    int verbose = 0, c;
    while ((c = getopt(argc, argv, "v")) != -1) {
        if (c == 'v') verbose = 1;
        else { fprintf(stderr, "usage: host [-v] name|address\n"); return 2; }
    }
    if (optind != argc - 1) { fprintf(stderr, "usage: host [-v] name|address\n"); return 2; }
    const char *name = argv[optind];
    struct in_addr a;
    if (verbose) {
        FILE *f = fopen("/etc/resolv.conf", "r");
        char line[256];
        if (f) {
            while (fgets(line, sizeof line, f))
                if (!strncmp(line, "nameserver", 10)) printf("Using server%s", line + 10);
            fclose(f);
        }
    }
    if (inet_pton(AF_INET, name, &a) == 1) {
        struct hostent *h = gethostbyaddr(&a, 4, AF_INET);
        if (!h) { printf("Host %s not found: 3(NXDOMAIN) (reverse lookups use /etc/hosts only)\n", name); return 1; }
        printf("%s domain name pointer %s.\n", name, h->h_name);
        return 0;
    }
    struct hostent *h = gethostbyname(name);
    if (!h) {
        const char *why = h_errno == HOST_NOT_FOUND ? "3(NXDOMAIN)" : h_errno == TRY_AGAIN ? "2(SERVFAIL) or timed out"
                        : h_errno == NO_DATA ? "no A record" : "server failure";
        printf("Host %s not found: %s\n", name, why);
        return 1;
    }
    if (in_hosts_file(name)) {
        for (int i = 0; h->h_addr_list[i]; i++) {
            char ip[16];
            inet_ntop(AF_INET, h->h_addr_list[i], ip, sizeof ip);
            printf("%s has address %s\n", name, ip);
        }
        return 0;
    }
    const char *prev = name;
    for (int i = 0; h->h_aliases[i]; i++) {
        if (!strcasecmp(h->h_aliases[i], name) && i == 0) continue;
        printf("%s is an alias for %s.\n", prev, h->h_aliases[i]);
        prev = h->h_aliases[i];
    }
    if (strcasecmp(prev, h->h_name)) printf("%s is an alias for %s.\n", prev, h->h_name);
    for (int i = 0; h->h_addr_list[i]; i++) {
        char ip[16];
        inet_ntop(AF_INET, h->h_addr_list[i], ip, sizeof ip);
        printf("%s has address %s\n", h->h_name, ip);
    }
    return 0;
}
