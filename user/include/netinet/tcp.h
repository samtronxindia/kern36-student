/* netinet/tcp.h - TCP socket options (IPPROTO_TCP level). */
#ifndef _NETINET_TCP_H
#define _NETINET_TCP_H
#define TCP_NODELAY 1         /* disable Nagle's algorithm */
#define TCP_MAXSEG 2          /* maximum segment size (read; set is accepted and clamps) */
#define TCP_KEEPIDLE 4
#define TCP_KEEPINTVL 5
#define TCP_KEEPCNT 6
#endif
