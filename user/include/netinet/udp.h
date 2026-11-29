/* netinet/udp.h - the UDP header (Linux struct udphdr). */
#ifndef _NETINET_UDP_H
#define _NETINET_UDP_H
#include <stdint.h>
struct udphdr { uint16_t source, dest, len, check; };
#endif
