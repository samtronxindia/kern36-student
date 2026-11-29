/* cat - concatenate files to standard output.  cat [-n] [-b] [-E] [FILE...]  ("-" = stdin)
 * Data is copied in 64 KiB chunks, so binary files and files without a final newline are
 * passed through unchanged. -n numbers all lines, -b only non-empty ones, -E marks line
 * ends with '$'. */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <err.h>
#include "util.h"

static int number, number_nonblank, show_ends;
static long lineno = 1;
static int at_line_start = 1;

/* Line-oriented copy for -n/-b/-E (state carries across chunks and files, like GNU). */
static int copy_numbered(int fd) {
    static char in[65536];
    char *out = xmalloc(sizeof in * 2 + 64);
    for (;;) {
        ssize_t n = read(fd, in, sizeof in);
        if (n < 0) { if (errno == EINTR) continue; free(out); return -1; }
        if (n == 0) break;
        size_t o = 0;
        for (ssize_t i = 0; i < n; i++) {
            char c = in[i];
            if (at_line_start && (number || (number_nonblank && c != '\n'))) {
                o += (size_t)snprintf(out + o, 32, "%6ld\t", lineno++);
            }
            if (c == '\n' && show_ends) out[o++] = '$';
            out[o++] = c;
            at_line_start = c == '\n';
            if (o > sizeof in * 2) {
                if (write_all(1, out, o) < 0) { free(out); errno = EPIPE; return -2; }
                o = 0;
            }
        }
        if (write_all(1, out, o) < 0) { free(out); return -2; }
    }
    free(out);
    return 0;
}

int main(int argc, char **argv) {
    int c;
    while ((c = getopt(argc, argv, "nbEu")) != -1) {
        switch (c) {
        case 'n': number = 1; break;
        case 'b': number_nonblank = 1; number = 0; break;
        case 'E': show_ends = 1; break;
        case 'u': break;
        default: fprintf(stderr, "usage: cat [-n] [-b] [-E] [FILE...]\n"); return 1;
        }
    }
    if (number_nonblank) number = 0;
    char *dash[] = { "-", 0 };
    char **files = optind < argc ? argv + optind : dash;
    int status = 0;
    for (; *files; files++) {
        int fd = open_input(*files);
        if (fd < 0) { status = 1; continue; }
        int which = 0, r;
        if (number || number_nonblank || show_ends) {
            r = copy_numbered(fd);
            which = r == -2;
        } else {
            r = copy_fd(fd, 1, &which);
        }
        if (r < 0) {
            if (which) { warn("write error"); return 1; }
            warn("%s", *files);
            status = 1;
        }
        if (fd != 0) close(fd);
    }
    return status;
}
