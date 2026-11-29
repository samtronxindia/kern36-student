/* lsblk - list block devices (k36_kinfo K36_KINFO_BLOCKDEVS).   lsblk [-b] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <err.h>
#include <k36_kinfo.h>
#include "util.h"

int main(int argc, char **argv) {
    int bytes = argc > 1 && !strcmp(argv[1], "-b");
    char *text = kinfo_text(K36_KINFO_BLOCKDEVS);
    if (!text) {
        if (errno == ENOSYS) errx(1, "needs kern36's k36_kinfo system call");
        err(1, "k36_kinfo");
    }
    printf("%-12s %-7s %8s %6s %2s %-5s %-11s %-11s %s\n", "NAME", "MAJ:MIN", "SIZE", "SECTOR", "RO", "TYPE",
           "CONTENT", "MOUNTPOINT", "MODEL");
    char *save, *line;
    for (line = strtok_r(text, "\n", &save); line; line = strtok_r(0, "\n", &save)) {
        if (line[0] == '#') continue;
        char *c[9];
        if (split_cols(line, c, 9) < 9) continue;
        int child = strcmp(c[5], "-") != 0;
        char size[32];
        if (bytes) snprintf(size, sizeof size, "%s", c[2]);
        else human_size(strtoull(c[2], 0, 10), size, sizeof size);
        char name[40];
        snprintf(name, sizeof name, "%s%s", child ? "`-" : "", c[0]);
        printf("%-12s %-7s %8s %6s %2s %-5s %-11s %-11s %s\n", name, c[1], size, c[3], c[4], child ? "part" : "disk",
               c[6], strcmp(c[7], "-") ? c[7] : "", strcmp(c[8], "-") ? c[8] : "");
    }
    free(text);
    return 0;
}
