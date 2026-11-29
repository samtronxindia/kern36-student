/* head - first part of files.   head [-n N | -N] [-c N] [-q] [-v] [FILE...]
 * -n -N prints all but the last N lines; -c counts bytes instead of lines. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <err.h>
#include "util.h"

static long long count = 10;
static int bytes, all_but;

static int head_fd(int fd) {
    static char buf[65536];
    if (all_but) {
        /* keep everything, print all but the last N lines/bytes at the end */
        struct strb { char *p; size_t len, cap; } s = { 0, 0, 0 };
        for (;;) {
            ssize_t n = read(fd, buf, sizeof buf);
            if (n < 0) { if (errno == EINTR) continue; free(s.p); return -1; }
            if (n == 0) break;
            if (s.len + (size_t)n > s.cap) { s.cap = (s.len + (size_t)n) * 2; s.p = xrealloc(s.p, s.cap); }
            memcpy(s.p + s.len, buf, (size_t)n);
            s.len += (size_t)n;
        }
        size_t end = s.len;
        if (bytes) end = (size_t)count >= s.len ? 0 : s.len - (size_t)count;
        else {
            long long lines = 0;
            /* walk back over count line ends (a final line without newline counts) */
            size_t i = s.len;
            if (i && s.p[i - 1] != '\n') lines = 0;
            while (i > 0 && lines < count) {
                i--;
                while (i > 0 && s.p[i - 1] != '\n') i--;
                lines++;
            }
            end = lines < count ? 0 : i;
        }
        int r = write_all(1, s.p, end);
        free(s.p);
        return r < 0 ? -2 : 0;
    }
    long long left = count;
    while (left > 0) {
        ssize_t n = read(fd, buf, sizeof buf);
        if (n < 0) { if (errno == EINTR) continue; return -1; }
        if (n == 0) break;
        size_t take = (size_t)n;
        if (bytes) {
            if ((long long)take > left) take = (size_t)left;
            left -= (long long)take;
        } else {
            for (size_t i = 0; i < (size_t)n; i++)
                if (buf[i] == '\n' && --left == 0) { take = i + 1; break; }
        }
        if (write_all(1, buf, take) < 0) return -2;
    }
    return 0;
}

int main(int argc, char **argv) {
    int quiet = 0, verbose = 0;
    /* old-style -N */
    if (argc > 1 && argv[1][0] == '-' && argv[1][1] >= '0' && argv[1][1] <= '9') {
        static char buf[32];
        snprintf(buf, sizeof buf, "-n%s", argv[1] + 1);
        argv[1] = buf;
    }
    int c;
    while ((c = getopt(argc, argv, "n:c:qv")) != -1) {
        switch (c) {
        case 'n': case 'c': {
            const char *a = optarg;
            all_but = *a == '-';
            if (*a == '-' || *a == '+') a++;
            count = parse_count(a);
            if (count < 0) errx(1, "invalid number of %s: '%s'", c == 'n' ? "lines" : "bytes", optarg);
            bytes = c == 'c';
            break;
        }
        case 'q': quiet = 1; break;
        case 'v': verbose = 1; break;
        default: fprintf(stderr, "usage: head [-n N] [-c N] [FILE...]\n"); return 1;
        }
    }
    char *dash[] = { "-", 0 };
    char **files = optind < argc ? argv + optind : dash;
    int n = optind < argc ? argc - optind : 1;
    int status = 0;
    for (int i = 0; i < n; i++) {
        int fd = open_input(files[i]);
        if (fd < 0) { status = 1; continue; }
        if ((n > 1 && !quiet) || verbose)
            printf("%s==> %s <==\n", i ? "\n" : "", strcmp(files[i], "-") ? files[i] : "standard input");
        fflush(stdout);
        int r = head_fd(fd);
        if (r == -2) { warn("write error"); return 1; }
        if (r < 0) { warn("error reading '%s'", files[i]); status = 1; }
        if (fd) close(fd);
    }
    return status;
}
