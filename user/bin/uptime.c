/* uptime - how long the system has been running.   uptime [-p] */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <err.h>
#include <sys/sysinfo.h>

int main(int argc, char **argv) {
    int pretty = 0, c;
    while ((c = getopt(argc, argv, "p")) != -1) {
        if (c != 'p') { fprintf(stderr, "usage: uptime [-p]\n"); return 2; }
        pretty = 1;
    }
    if (optind != argc) { fprintf(stderr, "usage: uptime [-p]\n"); return 2; }
    struct sysinfo si;
    if (sysinfo(&si) < 0) err(1, "sysinfo");
    long up = si.uptime;
    long d = up / 86400, h = up / 3600 % 24, m = up / 60 % 60;
    if (pretty) {
        printf("up");
        if (d) printf(" %ld day%s,", d, d == 1 ? "" : "s");
        if (h || d) printf(" %ld hour%s,", h, h == 1 ? "" : "s");
        printf(" %ld minute%s\n", m, m == 1 ? "" : "s");
        return 0;
    }
    time_t now = time(0);
    struct tm tm;
    gmtime_r(&now, &tm);
    printf(" %02d:%02d:%02d up ", tm.tm_hour, tm.tm_min, tm.tm_sec);
    if (d) printf("%ld day%s, ", d, d == 1 ? "" : "s");
    if (h) printf("%2ld:%02ld, ", h, m);
    else printf("%ld min, ", m);
    printf(" %u process%s,  load average: %lu.%02lu, %lu.%02lu, %lu.%02lu\n", si.procs, si.procs == 1 ? "" : "es",
           si.loads[0] >> 16, (si.loads[0] & 0xffff) * 100 >> 16, si.loads[1] >> 16, (si.loads[1] & 0xffff) * 100 >> 16,
           si.loads[2] >> 16, (si.loads[2] & 0xffff) * 100 >> 16);
    return 0;
}
