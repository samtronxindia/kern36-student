#ifndef KFS_KERNEL /* user-space test: empty in the kernel build (see wrap.sh) */
/* musl static "hello world" as an ABI conformance check: start-up (arch_prctl ARCH_SET_FS
 * for TLS, set_tid_address), stdio (writev/ioctl), malloc (brk and mmap), errno in TLS,
 * floating-point formatting (SSE), uname, clock_gettime, exit_group. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

static __thread int tls_var = 42;
static __thread char tls_buf[64];

int main(int argc, char **argv) {
    int bad = 0;
    printf("musl hello from pid %d (%s)\n", (int)getpid(), argc > 0 ? argv[0] : "?");
    fflush(stdout);
    if (tls_var != 42) { fprintf(stderr, "tls_var %d\n", tls_var); bad++; }
    tls_var++;
    strcpy(tls_buf, "tls ok");
    if (tls_var != 43 || strcmp(tls_buf, "tls ok")) bad++;
    char *small = malloc(1000), *big = malloc(8 << 20);
    if (!small || !big) bad++;
    else { memset(small, 1, 1000); memset(big, 2, 8 << 20); if (big[(8 << 20) - 1] != 2) bad++; }
    free(big); free(small);
    errno = 0;
    if (close(-1) != -1 || errno == 0) bad++;
    struct utsname u;
    if (uname(&u) || strcmp(u.sysname, "kern36") || strcmp(u.machine, "x86_64")) bad++;
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) || ts.tv_sec < 1600000000) bad++;
    char buf[64];
    volatile double d = 1.5;
    d *= 2.25;
    snprintf(buf, sizeof buf, "%.3f %g %e", d, d / 3, d * 1e10);
    if (strcmp(buf, "3.375 1.125 3.375000e+10")) { fprintf(stderr, "float format: %s\n", buf); bad++; }
    printf("musl checks: %s (%s)\n", bad ? "FAILED" : "ok", buf);
    return bad ? 1 : 0;
}
#endif
