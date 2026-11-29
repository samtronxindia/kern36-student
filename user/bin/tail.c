/* tail - last part of files.   tail [-n N | -N | -n +N] [-c N] [-f] [-q] [-v] [FILE...]
 * Seekable files are read backwards from the end in 64 KiB chunks, so tail of a huge file
 * is fast; pipes are read to the end, keeping only what is needed. -n +N starts at line
 * N. -f keeps the file open and prints what is appended (polling once a second). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <err.h>
#include <sys/stat.h>
#include "util.h"

static long long count = 10;
static int bytes, from_start, follow;

/* Read everything (for pipes) and print the tail. */
static int tail_stream(int fd) {
    char *p = 0;
    size_t len = 0, cap = 0;
    char buf[65536];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof buf);
        if (n < 0) { if (errno == EINTR) continue; free(p); return -1; }
        if (n == 0) break;
        if (len + (size_t)n > cap) { cap = (len + (size_t)n) * 2; p = xrealloc(p, cap); }
        memcpy(p + len, buf, (size_t)n);
        len += (size_t)n;
        /* keep memory bounded for long inputs when counting from the end */
        if (!from_start && len > (8u << 20)) {
            size_t keep = len;
            if (bytes) keep = (size_t)count < len ? (size_t)count : len;
            else {
                long long lines = 0;
                size_t i = len;
                if (i && p[i - 1] == '\n') i--;
                while (i > 0) { if (p[i - 1] == '\n' && ++lines == count) break; i--; }
                keep = len - i;
            }
            memmove(p, p + len - keep, keep);
            len = keep;
        }
    }
    size_t start;
    if (from_start) {
        if (bytes) start = count > 0 ? (size_t)(count - 1) : 0;
        else {
            long long line = 1;
            start = 0;
            while (start < len && line < count) { if (p[start] == '\n') line++; start++; }
        }
        if (start > len) start = len;
    } else if (bytes) {
        start = (size_t)count < len ? len - (size_t)count : 0;
    } else {
        long long lines = 0;
        size_t i = len;
        if (i && p[i - 1] == '\n') i--;
        while (i > 0) {
            if (p[i - 1] == '\n' && ++lines == count) break;
            i--;
        }
        start = count == 0 ? len : i;
    }
    int r = write_all(1, p + start, len - start);
    free(p);
    return r < 0 ? -2 : 0;
}

/* Seekable file: find the start by reading backwards. */
static int tail_file(int fd, off_t size) {
    if (from_start || size == 0) return tail_stream(fd);
    off_t start;
    if (bytes) start = count < size ? size - count : 0;
    else {
        char buf[65536];
        off_t pos = size;
        long long lines = 0;
        int first = 1;
        start = 0;
        while (pos > 0 && count > 0) {
            off_t chunk = pos < (off_t)sizeof buf ? pos : (off_t)sizeof buf;
            pos -= chunk;
            if (pread(fd, buf, (size_t)chunk, pos) != chunk) return -1;
            for (off_t i = chunk; i > 0; i--) {
                if (first) { first = 0; if (buf[i - 1] == '\n') continue; }
                if (buf[i - 1] == '\n' && ++lines == count) { start = pos + i; goto found; }
            }
        }
        start = count == 0 ? size : 0;
    }
found:
    if (lseek(fd, start, SEEK_SET) < 0) return -1;
    int which = 0;
    if (copy_fd(fd, 1, &which) < 0) return which ? -2 : -1;
    return 0;
}

static void do_follow(int fd, const char *name) {
    struct stat st;
    off_t pos = lseek(fd, 0, SEEK_CUR);
    for (;;) {
        struct timespec ts = { 1, 0 };
        nanosleep(&ts, 0);
        if (fstat(fd, &st) < 0) break;
        if (st.st_size < pos) { fprintf(stderr, "tail: %s: file truncated\n", name); pos = 0; lseek(fd, 0, SEEK_SET); }
        if (st.st_size > pos || !S_ISREG(st.st_mode)) {
            int which = 0;
            if (copy_fd(fd, 1, &which) < 0 && which) return;
            pos = lseek(fd, 0, SEEK_CUR);
        }
    }
}

int main(int argc, char **argv) {
    int quiet = 0, verbose = 0;
    static char nbuf[32];
    if (argc > 1 && (argv[1][0] == '-' || argv[1][0] == '+') && argv[1][1] >= '0' && argv[1][1] <= '9') {
        snprintf(nbuf, sizeof nbuf, "-n%s%s", argv[1][0] == '+' ? "+" : "", argv[1] + 1);
        argv[1] = nbuf;
    }
    int c;
    while ((c = getopt(argc, argv, "n:c:fFqv")) != -1) {
        switch (c) {
        case 'n': case 'c': {
            const char *a = optarg;
            from_start = *a == '+';
            if (*a == '+' || *a == '-') a++;
            count = parse_count(a);
            if (count < 0) errx(1, "invalid number of %s: '%s'", c == 'n' ? "lines" : "bytes", optarg);
            bytes = c == 'c';
            break;
        }
        case 'f': case 'F': follow = 1; break;
        case 'q': quiet = 1; break;
        case 'v': verbose = 1; break;
        default: fprintf(stderr, "usage: tail [-n N] [-c N] [-f] [FILE...]\n"); return 1;
        }
    }
    char *dash[] = { "-", 0 };
    char **files = optind < argc ? argv + optind : dash;
    int n = optind < argc ? argc - optind : 1;
    int status = 0, last_fd = -1;
    for (int i = 0; i < n; i++) {
        int fd = open_input(files[i]);
        if (fd < 0) { status = 1; continue; }
        if ((n > 1 && !quiet) || verbose)
            printf("%s==> %s <==\n", i ? "\n" : "", strcmp(files[i], "-") ? files[i] : "standard input");
        fflush(stdout);
        struct stat st;
        int r = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) ? tail_file(fd, st.st_size) : tail_stream(fd);
        if (r == -2) { warn("write error"); return 1; }
        if (r < 0) { warn("error reading '%s'", files[i]); status = 1; }
        if (follow && i == n - 1) last_fd = fd;
        else if (fd) close(fd);
    }
    if (follow && last_fd >= 0) do_follow(last_fd, files[n - 1]);
    return status;
}
