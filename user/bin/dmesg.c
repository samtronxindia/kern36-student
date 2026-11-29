/* dmesg - print the kernel's log messages.   dmesg [-t]
 *
 * The kernel keeps everything it prints (kprintf) in a 128 KiB ring buffer in memory, each
 * line prefixed with the time since boot, "[    1.234567] " (kernel/lib/printk.c). dmesg
 * fetches a copy with k36_kinfo(K36_KINFO_KLOG) and prints it; -t leaves the times out.
 * When the ring has wrapped, the oldest messages are gone (the serial port still saw them). */
#include <errno.h>
#include <err.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <k36_kinfo.h>
#include "util.h"

int main(int argc, char **argv) {
    int notime = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-t")) notime = 1;
        else {
            fprintf(stderr, "usage: dmesg [-t]\n");
            return 2;
        }
    }
    char *text = kinfo_text(K36_KINFO_KLOG);
    if (!text) {
        if (errno == ENOSYS) errx(1, "needs kern36's k36_kinfo system call");
        if (errno == EINVAL) errx(1, "this kernel has no log buffer (k36_kinfo %d)", K36_KINFO_KLOG);
        err(1, "k36_kinfo");
    }
    for (char *line = text, *next; *line; line = next) {
        next = strchr(line, '\n');
        next = next ? next + 1 : line + strlen(line);
        char *s = line;
        if (notime && *s == '[') {
            char *close = strchr(s, ']');
            if (close && close < next) s = close + (close[1] == ' ' ? 2 : 1);
        }
        fwrite(s, 1, (size_t)(next - s), stdout);
    }
    free(text);
    return 0;
}
