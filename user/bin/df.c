/* df - report filesystem space.   df [-h] [-k] [-i] [-T] [PATH...]
 * Without arguments it reports the root filesystem (give a PATH for another mount, e.g. df /home). */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <err.h>
#include <sys/statfs.h>
#include <sys/stat.h>
#include "util.h"
#include <k36.h>

static int human, inodes, show_type;

static const char *fs_name(long type) {
    switch ((unsigned long)type) {
    case 0xef53: return "ext4";
    case 0x01021994: return "tmpfs";
    case 0x794c7630: return "overlay";
    case 0x9fa0: return "proc";
    case 0x62656572: return "sysfs";
    case 0x58465342: return "xfs";
    case 0x9123683e: return "btrfs";
    case 0x4d44: return "vfat";
    }
    return k36_is_kern36() ? "k36fs" : "-";
}

static void cell(unsigned long long bytes, char *out, size_t cap) {
    if (human) human_size(bytes, out, cap);
    else snprintf(out, cap, "%llu", bytes / 1024);
}

int main(int argc, char **argv) {
    int c;
    while ((c = getopt(argc, argv, "hkiTaP")) != -1) {
        switch (c) {
        case 'h': human = 1; break;
        case 'k': human = 0; break;
        case 'i': inodes = 1; break;
        case 'T': show_type = 1; break;
        case 'a': case 'P': break;
        default: fprintf(stderr, "usage: df [-hkiT] [PATH...]\n"); return 1;
        }
    }
    char *root[] = { "/", 0 };
    char **paths = optind < argc ? argv + optind : root;
    if (inodes) printf("%-14s%s %10s %10s %10s %5s %s\n", "Filesystem", show_type ? " Type    " : "", "Inodes", "IUsed", "IFree", "IUse%", "Mounted on");
    else printf("%-14s%s %10s %10s %10s %5s %s\n", "Filesystem", show_type ? " Type    " : "", human ? "Size" : "1K-blocks", "Used", "Avail", "Use%", "Mounted on");
    int status = 0;
    for (; *paths; paths++) {
        struct statfs s;
        if (statfs(*paths, &s) < 0) { warn("%s", *paths); status = 1; continue; }
        const char *name = fs_name(s.f_type);
        const char *where = optind < argc ? *paths : "/";
        char type[16] = "";
        if (show_type) snprintf(type, sizeof type, " %-8s", name);
        if (inodes) {
            unsigned long long used = s.f_files - s.f_ffree;
            unsigned pct = s.f_files ? (unsigned)((used * 100 + s.f_files - 1) / s.f_files) : 0;
            printf("%-14s%s %10llu %10llu %10llu %4u%% %s\n", name, type, (unsigned long long)s.f_files, used,
                   (unsigned long long)s.f_ffree, pct, where);
            continue;
        }
        unsigned long long bs = (unsigned long long)(s.f_frsize ? s.f_frsize : s.f_bsize);
        unsigned long long total = s.f_blocks * bs, avail = s.f_bavail * bs, used = (s.f_blocks - s.f_bfree) * bs;
        unsigned long long denom = used + avail;
        unsigned pct = denom ? (unsigned)((used * 100 + denom - 1) / denom) : 0;
        char a[32], b[32], d[32];
        cell(total, a, sizeof a);
        cell(used, b, sizeof b);
        cell(avail, d, sizeof d);
        printf("%-14s%s %10s %10s %10s %4u%% %s\n", name, type, a, b, d, pct, where);
    }
    return status;
}
