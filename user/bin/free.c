/* free - show memory use.   free [-b | -k | -m | -g | -h]
 * Numbers come from sysinfo(2) (and kern36's k36_kinfo MEMINFO when available). */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <err.h>
#include <sys/sysinfo.h>
#include "util.h"

static int unit = 1024, human;

static void cell(unsigned long long v, char *b, size_t cap) {
    if (human) human_size(v, b, cap);
    else snprintf(b, cap, "%llu", v / (unsigned)unit);
}

int main(int argc, char **argv) {
    int c;
    while ((c = getopt(argc, argv, "bkmgh")) != -1) {
        switch (c) {
        case 'b': unit = 1; break;
        case 'k': unit = 1024; break;
        case 'm': unit = 1024 * 1024; break;
        case 'g': unit = 1024 * 1024 * 1024; break;
        case 'h': human = 1; break;
        default: fprintf(stderr, "usage: free [-b|-k|-m|-g|-h]\n"); return 1;
        }
    }
    struct sysinfo si;
    if (sysinfo(&si) < 0) err(1, "sysinfo");
    unsigned long long mu = si.mem_unit ? si.mem_unit : 1;
    unsigned long long total = si.totalram * mu, freem = si.freeram * mu, shared = si.sharedram * mu,
                       buffers = si.bufferram * mu, stotal = si.totalswap * mu, sfree = si.freeswap * mu;
    unsigned long long used = total - freem - buffers;
    char a[6][32];
    cell(total, a[0], 32); cell(used, a[1], 32); cell(freem, a[2], 32);
    cell(shared, a[3], 32); cell(buffers, a[4], 32); cell(freem + buffers, a[5], 32);
    printf("%15s %11s %11s %11s %11s %11s\n", "total", "used", "free", "shared", "buff/cache", "available");
    printf("%-7s %7s %11s %11s %11s %11s %11s\n", "Mem:", a[0], a[1], a[2], a[3], a[4], a[5]);
    cell(stotal, a[0], 32); cell(stotal - sfree, a[1], 32); cell(sfree, a[2], 32);
    printf("%-7s %7s %11s %11s\n", "Swap:", a[0], a[1], a[2]);
    return 0;
}
