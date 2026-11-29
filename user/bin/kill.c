/* kill - send a signal.   kill [-s SIGNAL | -SIGNAL | -n NUM] PID...   kill -l [NUM]
 * A negative PID names a process group ("kill -- -5" or "kill -s TERM -5"). The first word
 * that starts with '-' is always a signal, so "kill -5" is signal 5 with no target: usage. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <err.h>

static int usage(void) {
    fprintf(stderr, "usage: kill [-s SIGNAL | -SIGNAL] PID...\n       kill -l [NUMBER]\n");
    return 1;
}

int main(int argc, char **argv) {
    int sig = SIGTERM, i = 1;
    if (argc < 2) return usage();
    if (!strcmp(argv[1], "-l") || !strcmp(argv[1], "-L")) {
        if (argc > 2) {
            int n = atoi(argv[2]);
            if (n > 128) n -= 128;
            const char *nm = sig_name(n);
            if (!nm) { int s = sig_number(argv[2]); if (s < 0) errx(1, "unknown signal '%s'", argv[2]); printf("%d\n", s); return 0; }
            puts(nm);
            return 0;
        }
        for (int s = 1; s < 32; s++) printf("%2d) SIG%-8s%s", s, sig_name(s), s % 5 == 0 || s == 31 ? "\n" : " ");
        return 0;
    }
    if (!strcmp(argv[1], "-s") || !strcmp(argv[1], "-n")) {
        if (argc < 3) errx(1, "option requires an argument");
        sig = sig_number(argv[2]);
        if (sig < 0) errx(1, "unknown signal '%s'", argv[2]);
        i = 3;
    } else if (argv[1][0] == '-' && argv[1][1] && strcmp(argv[1], "--")) {
        sig = sig_number(argv[1] + 1);
        if (sig < 0) errx(1, "unknown signal '%s'", argv[1] + 1);
        i = 2;
    }
    if (i < argc && !strcmp(argv[i], "--")) i++;
    if (i >= argc) return usage();   /* "kill -9" alone is a signal without a target, not a group */
    int status = 0;
    for (; i < argc; i++) {
        char *end;
        long pid = strtol(argv[i], &end, 10);
        if (*end || end == argv[i]) { warnx("'%s': not a process id", argv[i]); status = 1; continue; }
        if (kill((pid_t)pid, sig) < 0) { warn("(%ld)", pid); status = 1; }
    }
    return status;
}
