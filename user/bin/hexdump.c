/* hexdump - show file contents in hexadecimal.   hexdump [-C] [-v] [-s OFFSET] [-n LENGTH] [FILE...]
 * -C: canonical "offset  16 hex bytes  |ASCII|" layout; default: 16-bit words. Repeated
 * lines are replaced by a single '*' unless -v. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <err.h>
#include "util.h"

static int canonical, show_all;
static unsigned long long offset_arg, length = (unsigned long long)-1;

static void line_out(unsigned long long off, const unsigned char *b, int n) {
    if (canonical) {
        printf("%08llx ", off);
        for (int i = 0; i < 16; i++) {
            if (i == 8) putchar(' ');
            if (i < n) printf(" %02x", b[i]);
            else printf("   ");
        }
        printf("  |");
        for (int i = 0; i < n; i++) putchar(b[i] >= 32 && b[i] < 127 ? b[i] : '.');
        printf("|\n");
    } else {
        printf("%07llx", off);
        for (int i = 0; i < n; i += 2) {
            unsigned v = b[i] | (i + 1 < n ? (unsigned)b[i + 1] << 8 : 0);
            printf(" %04x", v);
        }
        putchar('\n');
    }
}

static unsigned long long parse_num(const char *s) {
    char *end;
    unsigned long long v = strtoull(s, &end, 0);
    if (*end == 'k' || *end == 'K') { v *= 1024; end++; }
    else if (*end == 'm' || *end == 'M') { v *= 1024 * 1024; end++; }
    if (*end) errx(1, "invalid number '%s'", s);
    return v;
}

int main(int argc, char **argv) {
    int c;
    while ((c = getopt(argc, argv, "Cvs:n:")) != -1) {
        switch (c) {
        case 'C': canonical = 1; break;
        case 'v': show_all = 1; break;
        case 's': offset_arg = parse_num(optarg); break;
        case 'n': length = parse_num(optarg); break;
        default: fprintf(stderr, "usage: hexdump [-Cv] [-s OFFSET] [-n LENGTH] [FILE...]\n"); return 1;
        }
    }
    char *dash[] = { "-", 0 };
    char **files = optind < argc ? argv + optind : dash;
    unsigned char line[16], prev[16];
    int have_prev = 0, starred = 0, fill = 0, status = 0;
    unsigned long long off = offset_arg, skip = offset_arg, left = length;
    for (; *files && left; files++) {
        int fd = open_input(*files);
        if (fd < 0) { status = 1; continue; }
        if (skip) {
            off_t r = lseek(fd, (off_t)skip, SEEK_SET);
            if (r >= 0) skip = 0;
        }
        unsigned char buf[4096];
        for (;;) {
            ssize_t n = read(fd, buf, sizeof buf);
            if (n < 0) { if (errno == EINTR) continue; warn("%s", *files); status = 1; break; }
            if (n == 0) break;
            ssize_t i = 0;
            if (skip) { ssize_t k = (ssize_t)skip < n ? (ssize_t)skip : n; i = k; skip -= (unsigned long long)k; }
            for (; i < n && left; i++, left--) {
                line[fill++] = buf[i];
                if (fill < 16) continue;
                if (!show_all && have_prev && !memcmp(line, prev, 16)) {
                    if (!starred) { puts("*"); starred = 1; }
                } else {
                    line_out(off, line, 16);
                    starred = 0;
                }
                memcpy(prev, line, 16);
                have_prev = 1;
                off += 16;
                fill = 0;
            }
            if (!left) break;
        }
        if (fd) close(fd);
    }
    if (fill) { line_out(off, line, fill); off += (unsigned long long)fill; }
    if (off > offset_arg || have_prev) printf(canonical ? "%08llx\n" : "%07llx\n", off);
    return status;
}
