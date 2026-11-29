/* mount - list mounted filesystems, or mount one.
 *   mount                               list (from k36_kinfo K36_KINFO_MOUNTS)
 *   mount [-r] [-t TYPE] DEVICE DIR     mount(2); TYPE defaults to k36fs */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <err.h>
#include <sys/mount.h>
#include <k36_kinfo.h>
#include "util.h"

int main(int argc, char **argv) {
    int c, ro = 0;
    const char *type = "k36fs";
    while ((c = getopt(argc, argv, "rwt:o:")) != -1) {
        switch (c) {
        case 'r': ro = 1; break;
        case 'w': ro = 0; break;
        case 't': type = optarg; break;
        case 'o': if (strstr(optarg, "ro")) ro = 1; break;
        default: fprintf(stderr, "usage: mount [-r] [-t TYPE] [DEVICE DIR]\n"); return 1;
        }
    }
    if (optind == argc) {
        char *text = kinfo_text(K36_KINFO_MOUNTS);
        if (!text) {
            if (errno == ENOSYS) errx(1, "listing mounts needs kern36's k36_kinfo system call");
            err(1, "k36_kinfo");
        }
        char *save, *line;
        for (line = strtok_r(text, "\n", &save); line; line = strtok_r(0, "\n", &save)) {
            if (line[0] == '#') continue;
            char *col[10];
            int n = split_cols(line, col, 10);
            if (n < 4) continue;
            printf("%s on %s type %s (%s", col[0], col[1], col[2], strcmp(col[3], "0") ? "ro" : "rw");
            if (n >= 10 && strcmp(col[9], "-")) printf(", label '%s'", col[9]);
            printf(")\n");
        }
        free(text);
        return 0;
    }
    if (argc - optind != 2) { fprintf(stderr, "usage: mount [-r] [-t TYPE] [DEVICE DIR]\n"); return 1; }
    if (mount(argv[optind], argv[optind + 1], type, ro ? MS_RDONLY : 0, 0) < 0)
        err(1, "%s on %s", argv[optind], argv[optind + 1]);
    return 0;
}
