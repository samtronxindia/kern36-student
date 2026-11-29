/* fsck.k36fs - read-only consistency check. Usage: fsck.k36fs [-v] IMAGE[@offset:size]
 * Exit status: 0 clean, 1 problems found, 8 could not check (I/O, not K36FS, usage). */
#include "imgdev.h"
#include "k36fs.h"
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void report(void *ctx, const char *msg) { (void)ctx; printf("fsck.k36fs: %s\n", msg); }

int main(int argc, char **argv) {
    unsigned flags = 0;
    int c;
    while ((c = getopt(argc, argv, "v")) != -1) {
        if (c == 'v') flags |= KFS_FSCK_VERBOSE;
        else { fprintf(stderr, "usage: fsck.k36fs [-v] IMAGE[@offset:size]\n"); return 8; }
    }
    if (optind != argc - 1) { fprintf(stderr, "usage: fsck.k36fs [-v] IMAGE[@offset:size]\n"); return 8; }
    struct imgdev d;
    if (imgdev_open(&d, argv[optind], 1) < 0) return 8;
    if (kfs_probe(&d.bd) < 0) { fprintf(stderr, "fsck.k36fs: %s: no K36FS superblock\n", argv[optind]); return 8; }
    int r = kfs_fsck(&d.bd, flags, report, NULL);
    imgdev_close(&d);
    if (r < 0) { fprintf(stderr, "fsck.k36fs: check failed: %s\n", kfs_strerror(r)); return 8; }
    if (r > 0) { printf("fsck.k36fs: %s: %d problem(s) found\n", argv[optind], r); return 1; }
    printf("fsck.k36fs: %s: clean\n", argv[optind]);
    return 0;
}
