/* k36_net.h - k36_netinfo(2), kern36 system call 1010: network state as text, for netstat,
 * ifconfig, route, arp and the tests. Copy of kernel/include/kernel/net_info.h; keep in sync.
 *
 *   long k36_netinfo(int what, char *buf, size_t cap);
 *
 * Same conventions as k36_kinfo: writes at most cap bytes (NUL-terminated if it fits) and
 * returns the length of the whole text; lines starting with '#' name the columns; columns
 * are separated by one space; '-' is an empty field. Readable by everybody. On Linux the
 * call fails with ENOSYS. */
#ifndef _K36_NET_H
#define _K36_NET_H
#include <stddef.h>
#define SYS_k36_netinfo 1010
/* NAME INDEX FLAGS(hex) MTU MAC ADDR NETMASK BROADCAST RX_PKTS RX_BYTES RX_ERR RX_DROP
 * TX_PKTS TX_BYTES TX_ERR TX_DROP IRQMODE DRIVER   (DRIVER may contain spaces) */
#define K36_NET_IFACES  1
/* DEST NETMASK GATEWAY FLAGS IFACE METRIC   (FLAGS: U up, G gateway, H host) */
#define K36_NET_ROUTES  2
/* PROTO LOCAL REMOTE STATE RECVQ SENDQ OWNER_PID   (addresses a.b.c.d:port) */
#define K36_NET_SOCKETS 3
/* "key value" lines: counters and live object counts (used by the leak tests) */
#define K36_NET_STATS   4
/* IP MAC STATE IFACE EXPIRES_MS */
#define K36_NET_ARP     5
long k36_netinfo(int what, char *buf, size_t cap);
#endif
