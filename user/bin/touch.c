/* touch - set file times to now, creating empty files that do not exist.
 *   touch [-c] [-a] [-m] [-d @SECONDS] FILE...    -c: do not create */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <err.h>
#include <sys/stat.h>

int main(int argc, char **argv) {
    int c, nocreate = 0, only_a = 0, only_m = 0;
    struct timespec t[2] = { { 0, UTIME_NOW }, { 0, UTIME_NOW } };
    while ((c = getopt(argc, argv, "camd:")) != -1) {
        switch (c) {
        case 'c': nocreate = 1; break;
        case 'a': only_a = 1; break;
        case 'm': only_m = 1; break;
        case 'd': {
            if (optarg[0] != '@') errx(1, "only -d @SECONDS is supported");
            char *end;
            long s = strtol(optarg + 1, &end, 10);
            if (*end) errx(1, "invalid date '%s'", optarg);
            t[0].tv_sec = t[1].tv_sec = s;
            t[0].tv_nsec = t[1].tv_nsec = 0;
            break;
        }
        default: fprintf(stderr, "usage: touch [-cam] [-d @SECONDS] FILE...\n"); return 1;
        }
    }
    if (only_a && !only_m) t[1].tv_nsec = UTIME_OMIT;
    if (only_m && !only_a) t[0].tv_nsec = UTIME_OMIT;
    if (optind >= argc) { warnx("missing file operand"); return 1; }
    int status = 0;
    for (int i = optind; i < argc; i++) {
        if (utimensat(AT_FDCWD, argv[i], t, 0) == 0) continue;
        if (errno != ENOENT) { warn("setting times of '%s'", argv[i]); status = 1; continue; }
        if (nocreate) continue;
        int fd = open(argv[i], O_WRONLY | O_CREAT | O_CLOEXEC, 0666);
        if (fd < 0) { warn("cannot touch '%s'", argv[i]); status = 1; continue; }
        close(fd);
        if ((t[0].tv_nsec != UTIME_NOW || t[1].tv_nsec != UTIME_NOW) && utimensat(AT_FDCWD, argv[i], t, 0) < 0)
            warn("setting times of '%s'", argv[i]);
    }
    return status;
}
