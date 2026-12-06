/* mounthome - mount the home disk on /home, so that the users' own files outlive a rebuild
 * of the root disk.
 *
 *   mounthome          find the home volume and mount it on /home
 *   mounthome -n       only print which device would be used
 *   mounthome -u       unmount /home
 *
 * `make fsimage` (and `make run` after a user program changed) makes the root disk again from
 * the source tree, so files created inside kern36 would be lost with it. The home disk is a
 * second K36FS volume, labelled "k36-home", that the build makes once (home.img) and never
 * touches again; `make run` attaches it. /etc/rc runs `mounthome` at every boot, and the
 * shutdown entry of /etc/inittab runs `mounthome -u`.
 *
 * Which device: an unmounted disk or partition that holds a K36FS file system whose label is
 * "k36-home". The label is only known once a volume is mounted, so each candidate is mounted
 * on /home and unmounted again if the label is a different one. Without a home volume (the
 * graders and the release image have none) /home is simply a directory of the root disk, and
 * mounthome says nothing. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <k36_kinfo.h>
#include "util.h"

#define HOME_LABEL "k36-home"
#define HOME_DIR "/home"

/* The label of what is mounted on /home ("" if none or no label); -1 if nothing is mounted. */
static int home_label(char *out, size_t cap) {
    char *text = kinfo_text(K36_KINFO_MOUNTS), *save, *line;
    int found = -1;
    if (!text) return -1;
    for (line = strtok_r(text, "\n", &save); line; line = strtok_r(0, "\n", &save)) {
        if (line[0] == '#') continue;
        char *col[10];
        int n = split_cols(line, col, 10);
        /* DEVICE MOUNTPOINT TYPE RO ... LABEL(col 9) */
        if (n < 4 || strcmp(col[1], HOME_DIR)) continue;
        snprintf(out, cap, "%s", n >= 10 && strcmp(col[9], "-") ? col[9] : "");
        found = 0;
    }
    free(text);
    return found;
}

int main(int argc, char **argv) {
    int c, dry = 0, un = 0;
    while ((c = getopt(argc, argv, "nu")) != -1) {
        if (c == 'n') dry = 1;
        else if (c == 'u') un = 1;
        else { fprintf(stderr, "usage: mounthome [-n] [-u]\n"); return 2; }
    }
    char label[64];
    if (un) {
        if (home_label(label, sizeof label) < 0) return 0;           /* nothing mounted there */
        if (umount(HOME_DIR) < 0) { fprintf(stderr, "mounthome: umount %s: %s\n", HOME_DIR, strerror(errno)); return 1; }
        return 0;
    }
    if (home_label(label, sizeof label) == 0) {
        if (!dry) printf("mounthome: %s is already a mounted volume\n", HOME_DIR);
        return 0;
    }
    char *text = kinfo_text(K36_KINFO_BLOCKDEVS);
    if (!text) {
        fprintf(stderr, "mounthome: cannot list block devices (%s)%s\n", strerror(errno),
                errno == ENOSYS ? ": this is not kern36" : "");
        return 1;
    }
    if (access(HOME_DIR, F_OK) < 0 && mkdir(HOME_DIR, 0755) < 0) {
        fprintf(stderr, "mounthome: mkdir %s: %s\n", HOME_DIR, strerror(errno));
        free(text);
        return 1;
    }
    char *save, *line;
    for (line = strtok_r(text, "\n", &save); line; line = strtok_r(0, "\n", &save)) {
        if (line[0] == '#') continue;
        char *col[9];
        int n = split_cols(line, col, 9);
        /* NAME MAJ:MIN SIZE SECTOR RO PARENT CONTENT MOUNTPOINT [MODEL] */
        if (n < 8 || strcmp(col[6], "k36fs") || strcmp(col[7], "-")) continue;
        /* read-only first: looking at a volume that is not ours must not change it */
        if (mount(col[0], HOME_DIR, "k36fs", MS_RDONLY, 0) < 0) continue;
        int mine = home_label(label, sizeof label) == 0 && !strcmp(label, HOME_LABEL);
        if (umount(HOME_DIR) < 0) {
            fprintf(stderr, "mounthome: umount %s after looking at %s: %s\n", HOME_DIR, col[0], strerror(errno));
            free(text);
            return 1;
        }
        if (!mine) continue;
        if (dry) { printf("%s\n", col[0]); free(text); return 0; }
        if (mount(col[0], HOME_DIR, "k36fs", 0, 0) < 0) {
            fprintf(stderr, "mounthome: mount %s on %s: %s\n", col[0], HOME_DIR, strerror(errno));
            free(text);
            return 1;
        }
        printf("mounthome: %s (home disk) mounted on %s\n", col[0], HOME_DIR);
        free(text);
        return 0;
    }
    free(text);
    return 0;      /* no home volume: /home stays a directory of the root disk */
}
