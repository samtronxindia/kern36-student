/* yes - print a line (default "y") over and over until killed.   yes [STRING...] */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "util.h"

int main(int argc, char **argv) {
    char line[4096];
    size_t n = 0;
    if (argc < 2) { strcpy(line, "y\n"); n = 2; }
    for (int i = 1; i < argc && n < sizeof line - 2; i++) {
        size_t l = strlen(argv[i]);
        if (n + l + 2 > sizeof line) l = sizeof line - 2 - n;
        if (i > 1) line[n++] = ' ';
        memcpy(line + n, argv[i], l);
        n += l;
    }
    if (argc >= 2) line[n++] = '\n';
    /* fill a buffer with copies so each write(2) carries many lines */
    static char buf[16384];
    size_t b = 0;
    while (b + n <= sizeof buf) { memcpy(buf + b, line, n); b += n; }
    for (;;) if (write_all(1, buf, b) < 0) return 1;
}
