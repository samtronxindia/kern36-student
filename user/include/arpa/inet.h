/* arpa/inet.h - address conversion. AF_INET only (inet_pton/ntop return -1/EAFNOSUPPORT
 * for anything else, AF_INET6 included). */
#ifndef _ARPA_INET_H
#define _ARPA_INET_H
#include <netinet/in.h>
int inet_pton(int af, const char *restrict src, void *restrict dst);    /* 1, 0 bad, -1 */
const char *inet_ntop(int af, const void *restrict src, char *restrict dst, socklen_t size);
int inet_aton(const char *cp, struct in_addr *inp);   /* also a.b, a.b.c, hex/octal parts */
char *inet_ntoa(struct in_addr in);                   /* static buffer */
in_addr_t inet_addr(const char *cp);                  /* INADDR_NONE on error */
in_addr_t inet_network(const char *cp);
struct in_addr inet_makeaddr(in_addr_t net, in_addr_t host);
in_addr_t inet_lnaof(struct in_addr in);
in_addr_t inet_netof(struct in_addr in);
#endif
