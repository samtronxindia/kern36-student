/* umount - unmount a filesystem.   umount [-f] [-l] DIR|DEVICE... */
#include <stdio.h>
#include <unistd.h>
#include <err.h>
#include <sys/mount.h>

int main(int argc, char **argv) {
    int c, flags = 0;
    while ((c = getopt(argc, argv, "fl")) != -1) {
        if (c == 'f') flags |= MNT_FORCE;
        else if (c == 'l') flags |= MNT_DETACH;
        else { fprintf(stderr, "usage: umount [-fl] DIR...\n"); return 1; }
    }
    if (optind >= argc) { fprintf(stderr, "usage: umount [-fl] DIR...\n"); return 1; }
    int status = 0;
    for (int i = optind; i < argc; i++)
        if (umount2(argv[i], flags) < 0) { warn("%s", argv[i]); status = 1; }
    return status;
}
