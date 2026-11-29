/* socket.c - the BSD socket system call wrappers, select() over poll(), byte order helpers,
 * if_nametoindex. Owned by networking (docs/network.md). */
#include <sys/socket.h>
#include <sys/select.h>
#include <sys/ioctl.h>
#include <netinet/in.h>
#include <net/if.h>
#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <k36_net.h>
#include "internal.h"

#define R(x) return __sys_ret(x)

int socket(int domain, int type, int protocol) { return (int)__sys_ret(__sc3(SYS_socket, domain, type, protocol)); }
int socketpair(int domain, int type, int protocol, int sv[2]) { return (int)__sys_ret(__sc4(SYS_socketpair, domain, type, protocol, sv)); }
int bind(int fd, const struct sockaddr *a, socklen_t len) { return (int)__sys_ret(__sc3(SYS_bind, fd, a, len)); }
int listen(int fd, int backlog) { return (int)__sys_ret(__sc2(SYS_listen, fd, backlog)); }
int accept(int fd, struct sockaddr *restrict a, socklen_t *restrict len) { return (int)__sys_ret(__sc3(SYS_accept, fd, a, len)); }
int accept4(int fd, struct sockaddr *restrict a, socklen_t *restrict len, int flags) { return (int)__sys_ret(__sc4(SYS_accept4, fd, a, len, flags)); }
int connect(int fd, const struct sockaddr *a, socklen_t len) { return (int)__sys_ret(__sc3(SYS_connect, fd, a, len)); }
int shutdown(int fd, int how) { return (int)__sys_ret(__sc2(SYS_shutdown, fd, how)); }
ssize_t send(int fd, const void *buf, size_t n, int flags) { R(__sc6(SYS_sendto, fd, (long)buf, (long)n, flags, 0, 0)); }
ssize_t recv(int fd, void *buf, size_t n, int flags) { R(__sc6(SYS_recvfrom, fd, (long)buf, (long)n, flags, 0, 0)); }
ssize_t sendto(int fd, const void *buf, size_t n, int flags, const struct sockaddr *to, socklen_t tolen) {
    R(__sc6(SYS_sendto, fd, (long)buf, (long)n, flags, (long)to, (long)tolen));
}
ssize_t recvfrom(int fd, void *restrict buf, size_t n, int flags, struct sockaddr *restrict from, socklen_t *restrict fromlen) {
    R(__sc6(SYS_recvfrom, fd, (long)buf, (long)n, flags, (long)from, (long)fromlen));
}
ssize_t sendmsg(int fd, const struct msghdr *m, int flags) { R(__sc3(SYS_sendmsg, fd, m, flags)); }
ssize_t recvmsg(int fd, struct msghdr *m, int flags) { R(__sc3(SYS_recvmsg, fd, m, flags)); }
int getsockname(int fd, struct sockaddr *restrict a, socklen_t *restrict len) { return (int)__sys_ret(__sc3(SYS_getsockname, fd, a, len)); }
int getpeername(int fd, struct sockaddr *restrict a, socklen_t *restrict len) { return (int)__sys_ret(__sc3(SYS_getpeername, fd, a, len)); }
int getsockopt(int fd, int level, int name, void *restrict v, socklen_t *restrict len) { return (int)__sys_ret(__sc5(SYS_getsockopt, fd, level, name, v, len)); }
int setsockopt(int fd, int level, int name, const void *v, socklen_t len) { return (int)__sys_ret(__sc5(SYS_setsockopt, fd, level, name, v, len)); }
long k36_netinfo(int what, char *buf, size_t cap) { R(__sc3(SYS_k36_netinfo, what, buf, cap)); }

/* The macros in <netinet/in.h> do the work; these are for code that takes their address. */
#undef htons
#undef ntohs
#undef htonl
#undef ntohl
uint16_t htons(uint16_t x) { return __k36_bswap16(x); }
uint16_t ntohs(uint16_t x) { return __k36_bswap16(x); }
uint32_t htonl(uint32_t x) { return __k36_bswap32(x); }
uint32_t ntohl(uint32_t x) { return __k36_bswap32(x); }

/* select() on top of poll(): build one pollfd per descriptor in any of the sets, poll,
 * then rewrite the sets. Linux semantics kept: a descriptor that is not open is EBADF;
 * "readable" includes end of file / hang-up / error (a read would not block), "writable"
 * includes errors; the exception set reports POLLPRI only (urgent data, never produced);
 * the timeout is updated with the time left, like Linux does. */
int select(int nfds, fd_set *restrict rd, fd_set *restrict wr, fd_set *restrict ex,
           struct timeval *restrict tv) {
    if (nfds < 0 || nfds > FD_SETSIZE) { errno = EINVAL; return -1; }
    if (tv && (tv->tv_sec < 0 || tv->tv_usec < 0 || tv->tv_usec >= 1000000)) { errno = EINVAL; return -1; }
    struct pollfd small[64], *p = small;
    int n = 0;
    for (int fd = 0; fd < nfds; fd++)
        if ((rd && FD_ISSET(fd, rd)) || (wr && FD_ISSET(fd, wr)) || (ex && FD_ISSET(fd, ex))) n++;
    if (n > 64 && !(p = malloc(sizeof *p * (size_t)n))) { errno = ENOMEM; return -1; }
    int k = 0;
    for (int fd = 0; fd < nfds; fd++) {
        short ev = 0;
        if (rd && FD_ISSET(fd, rd)) ev |= POLLIN;
        if (wr && FD_ISSET(fd, wr)) ev |= POLLOUT;
        if (ex && FD_ISSET(fd, ex)) ev |= POLLPRI;
        if (!ev) continue;
        p[k].fd = fd;
        p[k].events = ev;
        p[k].revents = 0;
        k++;
    }
    long ms = -1;
    struct timespec t0 = { 0, 0 };
    if (tv) {
        ms = tv->tv_sec * 1000L + (tv->tv_usec + 999) / 1000;
        if (ms > 0x7fffffff) ms = 0x7fffffff;
        clock_gettime(CLOCK_MONOTONIC, &t0);
    }
    int r = poll(p, (nfds_t)n, (int)ms);
    if (r < 0) { if (p != small) free(p); return -1; }
    for (int i = 0; i < n; i++)
        if (p[i].revents & POLLNVAL) { if (p != small) free(p); errno = EBADF; return -1; }
    int count = 0;
    if (rd) FD_ZERO(rd);
    if (wr) FD_ZERO(wr);
    if (ex) FD_ZERO(ex);
    for (int i = 0; i < n; i++) {
        short re = p[i].revents, ev = p[i].events;
        if ((ev & POLLIN) && (re & (POLLIN | POLLHUP | POLLERR))) { FD_SET(p[i].fd, rd); count++; }
        if ((ev & POLLOUT) && (re & (POLLOUT | POLLERR))) { FD_SET(p[i].fd, wr); count++; }
        if ((ev & POLLPRI) && (re & POLLPRI)) { FD_SET(p[i].fd, ex); count++; }
    }
    if (tv) {
        struct timespec t1;
        clock_gettime(CLOCK_MONOTONIC, &t1);
        long used = (t1.tv_sec - t0.tv_sec) * 1000000L + (t1.tv_nsec - t0.tv_nsec) / 1000;
        long left = tv->tv_sec * 1000000L + tv->tv_usec - used;
        if (count == 0 || left < 0) left = 0;
        tv->tv_sec = left / 1000000;
        tv->tv_usec = left % 1000000;
    }
    if (p != small) free(p);
    return count;
}

unsigned int if_nametoindex(const char *name) {
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (s < 0) return 0;
    struct ifreq r;
    memset(&r, 0, sizeof r);
    strncpy(r.ifr_name, name, IFNAMSIZ - 1);
    int ok = ioctl(s, SIOCGIFINDEX, &r);
    close(s);
    return ok < 0 ? 0 : (unsigned)r.ifr_ifindex;
}

char *if_indextoname(unsigned int index, char *name) {
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (s < 0) return NULL;
    struct ifreq r;
    memset(&r, 0, sizeof r);
    r.ifr_ifindex = (int)index;
    int ok = ioctl(s, SIOCGIFNAME, &r);
    close(s);
    if (ok < 0) { errno = ENXIO; return NULL; }
    memcpy(name, r.ifr_name, IFNAMSIZ);
    name[IFNAMSIZ - 1] = 0;
    return name;
}
