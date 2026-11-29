/* chvt - switch the virtual console, or tell which one is shown.
 *   chvt N      show console N (1 ... 4): the same as pressing Alt+FN
 *   chvt -q     print the number of the console on the screen (Linux: fgconsole)
 * Works from any terminal, also from the serial line (which is tty1) and over a pipe, as
 * long as the process has a terminal: it uses standard input if that is a terminal, else
 * /dev/tty, else /dev/console. Any user may switch (Linux allows it only to the owner of the
 * console or to root). The ioctls are Linux's (<linux/vt.h>): VT_GETSTATE, VT_ACTIVATE,
 * VT_WAITACTIVE. Exit status 0, or 1 with a message. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/vt.h>

static void usage(void) {
    fprintf(stderr, "usage: chvt N      switch to virtual console N\n"
                    "       chvt -q     print the number of the active console\n");
    exit(1);
}

static int console_fd(struct vt_stat *vs) {
    static const char *const names[] = { "/dev/tty", "/dev/console" };
    if (isatty(0) && ioctl(0, VT_GETSTATE, vs) == 0) return 0;
    for (unsigned i = 0; i < sizeof names / sizeof names[0]; i++) {
        int fd = open(names[i], O_RDONLY | O_NOCTTY | O_CLOEXEC);
        if (fd < 0) continue;
        if (ioctl(fd, VT_GETSTATE, vs) == 0) return fd;
        close(fd);
    }
    return -1;
}

int main(int argc, char **argv) {
    if (argc != 2) usage();
    struct vt_stat vs;
    int fd = console_fd(&vs);
    if (fd < 0) {
        fprintf(stderr, "chvt: no virtual console here (not a terminal, or a terminal that is "
                        "not a console)\n");
        return 1;
    }
    if (!strcmp(argv[1], "-q")) {
        printf("%u\n", vs.v_active);
        return 0;
    }
    char *end;
    long n = strtol(argv[1], &end, 10);
    if (argv[1][0] == '-' || *end || end == argv[1]) usage();
    if (ioctl(fd, VT_ACTIVATE, n) < 0) {
        if (errno == ENXIO) fprintf(stderr, "chvt: there is no console %ld\n", n);
        else fprintf(stderr, "chvt: VT_ACTIVATE: %s\n", strerror(errno));
        return 1;
    }
    if (ioctl(fd, VT_WAITACTIVE, n) < 0 && errno != EINTR) {
        fprintf(stderr, "chvt: VT_WAITACTIVE: %s\n", strerror(errno));
        return 1;
    }
    return 0;
}
