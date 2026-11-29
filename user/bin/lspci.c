/* lspci - list PCI devices (k36_kinfo K36_KINFO_PCI).   lspci [-n]
 * One line per device: slot (bus:device.function), description, [vendor:device], and the
 * legacy interrupt line from configuration space; 255 there means "not connected", which
 * is printed as "(no irq)". -n: slot, class.subclass.prog-if and vendor:device only. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <err.h>
#include <k36_kinfo.h>
#include "util.h"

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "--help")) { printf("usage: lspci [-n]\n"); return 0; }
    if (argc > 2 || (argc == 2 && strcmp(argv[1], "-n"))) { fprintf(stderr, "usage: lspci [-n]\n"); return 2; }
    int numeric = argc > 1 && !strcmp(argv[1], "-n");
    char *text = kinfo_text(K36_KINFO_PCI);
    if (!text) {
        if (errno == ENOSYS) errx(1, "needs kern36's k36_kinfo system call");
        err(1, "k36_kinfo");
    }
    char *save, *line;
    for (line = strtok_r(text, "\n", &save); line; line = strtok_r(0, "\n", &save)) {
        if (line[0] == '#') continue;
        char *c[5];
        if (split_cols(line, c, 5) < 5) continue;
        if (numeric) printf("%s %s %s\n", c[0], c[2], c[1]);
        else if (!strcmp(c[3], "255") || !strcmp(c[3], "-")) printf("%s %s [%s] (no irq)\n", c[0], c[4], c[1]);
        else printf("%s %s [%s] (irq %s)\n", c[0], c[4], c[1], c[3]);
    }
    free(text);
    return 0;
}
