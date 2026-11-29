/* tee - copy standard input to standard output and to files.   tee [-a] [-i] [FILE...] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#include <err.h>
#include "util.h"

int main(int argc, char **argv) {
    int c, append = 0;
    while ((c = getopt(argc, argv, "ai")) != -1) {
        if (c == 'a') append = 1;
        else if (c == 'i') signal(SIGINT, SIG_IGN);
        else { fprintf(stderr, "usage: tee [-ai] [FILE...]\n"); return 1; }
    }
    int n = argc - optind, status = 0;
    int *fds = xmalloc(sizeof *fds * (size_t)(n + 1));
    fds[0] = 1;
    for (int i = 0; i < n; i++) {
        fds[i + 1] = open(argv[optind + i], O_WRONLY | O_CREAT | O_CLOEXEC | (append ? O_APPEND : O_TRUNC), 0666);
        if (fds[i + 1] < 0) { warn("%s", argv[optind + i]); status = 1; }
    }
    char buf[65536];
    for (;;) {
        ssize_t r = read(0, buf, sizeof buf);
        if (r < 0) { if (errno == EINTR) continue; warn("read error"); status = 1; break; }
        if (r == 0) break;
        for (int i = 0; i <= n; i++) {
            if (fds[i] < 0) continue;
            if (write_all(fds[i], buf, (size_t)r) < 0) {
                warn("%s", i ? argv[optind + i - 1] : "standard output");
                fds[i] = -1;
                status = 1;
            }
        }
    }
    for (int i = 1; i <= n; i++) if (fds[i] >= 0 && close(fds[i]) < 0) { warn("%s", argv[optind + i - 1]); status = 1; }
    return status;
}
