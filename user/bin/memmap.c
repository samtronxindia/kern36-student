/* memmap - the firmware's physical memory map and memory totals (k36_kinfo MEMMAP and
 * MEMINFO); the user-space version of the kernel shell's "mmap" and "mem" commands. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <err.h>
#include <k36_kinfo.h>
#include "util.h"

int main(void) {
    char *mi = kinfo_text(K36_KINFO_MEMINFO);
    if (!mi) {
        if (errno == ENOSYS) errx(1, "needs kern36's k36_kinfo system call");
        err(1, "k36_kinfo");
    }
    fputs(mi, stdout);
    free(mi);
    char *mm = kinfo_text(K36_KINFO_MEMMAP);
    if (!mm) { warn("memory map"); return 1; }
    printf("\n%-18s %-18s %12s  %s\n", "START", "END", "SIZE (KiB)", "TYPE");
    char *save, *line;
    for (line = strtok_r(mm, "\n", &save); line; line = strtok_r(0, "\n", &save)) {
        if (line[0] == '#') continue;
        char *c[4];
        if (split_cols(line, c, 4) < 4) continue;
        printf("%-18s %-18s %12s  %s\n", c[0], c[1], c[2], c[3]);
    }
    free(mm);
    return 0;
}
