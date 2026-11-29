/* mountboot - mount the EFI System Partition (FAT32) on /boot, so that the kernel and
 * bootloader packages can update /boot/kernel.elf and /boot/EFI/BOOT/BOOTX64.EFI.
 *
 *   mountboot          find the boot partition and mount it read-write on /boot
 *   mountboot -r       ... read-only
 *   mountboot -n       only print which device would be used
 *   mountboot -u       unmount /boot
 *
 * Which device: a GPT partition with the EFI System type (lsblk shows "efi-system"),
 * otherwise a whole disk that holds a FAT filesystem without a partition table (QEMU's
 * boot disk in `make run`). /etc/rc runs `mountboot` at every boot. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <k36_kinfo.h>
#include "util.h"

int main(int argc, char **argv) {
    int c, ro = 0, dry = 0, un = 0;
    while ((c = getopt(argc, argv, "rnu")) != -1) {
        if (c == 'r') ro = 1;
        else if (c == 'n') dry = 1;
        else if (c == 'u') un = 1;
        else { fprintf(stderr, "usage: mountboot [-r] [-n] [-u]\n"); return 2; }
    }
    if (un) {
        if (umount("/boot") < 0) { fprintf(stderr, "mountboot: umount /boot: %s\n", strerror(errno)); return 1; }
        return 0;
    }
    char *text = kinfo_text(K36_KINFO_BLOCKDEVS);
    if (!text) {
        fprintf(stderr, "mountboot: cannot list block devices (%s)%s\n", strerror(errno),
                errno == ENOSYS ? ": this is not kern36" : "");
        return 1;
    }
    char esp[32] = "", fat[32] = "", *save, *line;
    for (line = strtok_r(text, "\n", &save); line; line = strtok_r(0, "\n", &save)) {
        if (line[0] == '#') continue;
        char *col[9];
        int n = split_cols(line, col, 9);
        if (n < 8) continue;
        /* NAME MAJ:MIN SIZE SECTOR RO PARENT CONTENT MOUNTPOINT [MODEL] */
        if (!strcmp(col[7], "/boot")) {
            if (!dry) printf("mountboot: %s is already mounted on /boot\n", col[0]);
            else printf("%s\n", col[0]);
            free(text);
            return 0;
        }
        if (!strcmp(col[6], "efi-system") && !esp[0]) snprintf(esp, sizeof esp, "%s", col[0]);
        if (!strcmp(col[6], "fat") && !strcmp(col[5], "-") && !fat[0]) snprintf(fat, sizeof fat, "%s", col[0]);
    }
    free(text);
    const char *dev = esp[0] ? esp : fat[0] ? fat : 0;
    if (!dev) { fprintf(stderr, "mountboot: no EFI System Partition (or FAT boot disk) found\n"); return 1; }
    if (dry) { printf("%s\n", dev); return 0; }
    if (access("/boot", F_OK) < 0 && mkdir("/boot", 0755) < 0) {
        fprintf(stderr, "mountboot: mkdir /boot: %s\n", strerror(errno));
        return 1;
    }
    if (mount(dev, "/boot", "vfat", ro ? MS_RDONLY : 0, 0) < 0) {
        fprintf(stderr, "mountboot: mount %s on /boot: %s\n", dev, strerror(errno));
        return 1;
    }
    printf("mountboot: %s (EFI System Partition) mounted on /boot%s\n", dev, ro ? " read-only" : "");
    return 0;
}
