/* wc - count lines, words and bytes.   wc [-l] [-w] [-c] [-m] [FILE...]
 * A word is a maximal run of non-white-space characters. Output columns are aligned
 * like GNU wc. */
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <ctype.h>
#include <err.h>
#include <sys/stat.h>
#include "util.h"

struct counts { unsigned long long lines, words, bytes; };
static int do_l, do_w, do_c;

static int count_fd(int fd, struct counts *c) {
    static unsigned char buf[65536];
    int in_word = 0;
    for (;;) {
        ssize_t n = read(fd, buf, sizeof buf);
        if (n < 0) { if (errno == EINTR) continue; return -1; }
        if (n == 0) break;
        c->bytes += (unsigned long long)n;
        for (ssize_t i = 0; i < n; i++) {
            unsigned char ch = buf[i];
            if (ch == '\n') c->lines++;
            if (isspace(ch)) in_word = 0;
            else if (!in_word && (isprint(ch) || ch >= 0x80)) { in_word = 1; c->words++; }
        }
    }
    return 0;
}

static int width;

static void print(const struct counts *c, const char *name) {
    int first = 1;
    if (do_l) { printf("%*llu", first ? width : width + 1, c->lines); first = 0; }
    if (do_w) { printf(first ? "%*llu" : " %*llu", width, c->words); first = 0; }
    if (do_c) { printf(first ? "%*llu" : " %*llu", width, c->bytes); first = 0; }
    if (name) printf(" %s", name);
    putchar('\n');
}

int main(int argc, char **argv) {
    int c;
    while ((c = getopt(argc, argv, "lwcm")) != -1) {
        switch (c) {
        case 'l': do_l = 1; break;
        case 'w': do_w = 1; break;
        case 'c': case 'm': do_c = 1; break;
        default: fprintf(stderr, "usage: wc [-lwc] [FILE...]\n"); return 1;
        }
    }
    if (!do_l && !do_w && !do_c) do_l = do_w = do_c = 1;
    int nfields = do_l + do_w + do_c;
    char *dash[] = { "-", 0 };
    char **files = optind < argc ? argv + optind : dash;
    int n = optind < argc ? argc - optind : 1;
    /* GNU: the column width is the number of digits of the total size of all regular
     * files (at least 1), or 7 when some input is not a regular file; one count of one
     * file is printed without padding. */
    unsigned long long total_size = 0;
    int nonregular = 0;
    for (int i = 0; i < n; i++) {
        struct stat st;
        if (!strcmp(files[i], "-") ? fstat(0, &st) < 0 || !S_ISREG(st.st_mode)
                                   : stat(files[i], &st) < 0 || !S_ISREG(st.st_mode)) nonregular = 1;
        else total_size += (unsigned long long)st.st_size;
    }
    width = 1;
    for (unsigned long long v = total_size; v >= 10; v /= 10) width++;
    if (nonregular && width < 7) width = 7;
    if (nfields == 1 && n == 1) width = 1;
    struct counts total = { 0, 0, 0 };
    int status = 0;
    for (int i = 0; i < n; i++) {
        struct counts cnt = { 0, 0, 0 };
        int fd = open_input(files[i]);
        if (fd < 0) { status = 1; continue; }
        if (count_fd(fd, &cnt) < 0) { warn("%s", files[i]); status = 1; }
        if (fd) close(fd);
        print(&cnt, optind < argc ? files[i] : 0);
        total.lines += cnt.lines;
        total.words += cnt.words;
        total.bytes += cnt.bytes;
    }
    if (n > 1) print(&total, "total");
    return status;
}
