/* watch - run a command again and again, showing its output on a cleared screen.
 *   watch [-n SECONDS] [-t] COMMAND [ARG...]
 * Every SECONDS (default 2, tenths allowed: -n 0.5) the screen is cleared, a header line is
 * printed (unless -t) and COMMAND is run by /bin/sh -c, so pipes and quotes work:
 *   watch -n 1 'ps | head'
 * Stops on Ctrl+C. Exit status: 0 when interrupted, 2 on a usage error, 1 when the command
 * cannot be started.
 * Part of the kern36 extras repository (not in the base system). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <sys/wait.h>

#define MAX_TENTHS (24 * 60 * 60 * 10L)   /* longest interval: one day */

static volatile sig_atomic_t stop;
static void on_signal(int sig) { (void)sig; stop = 1; }

static int usage(void) {
    fprintf(stderr, "usage: watch [-n SECONDS] [-t] COMMAND [ARG...]\n");
    return 2;
}

/* "2", "0.5", "1.25" -> tenths of a second (integer arithmetic only, so this also works
 * when built with USER_FPU=0). Returns -1 for anything else or out of range. */
static long parse_tenths(const char *s) {
    long whole = 0, tenth = 0;
    const char *p = s;
    if (!*p) return -1;
    for (; *p >= '0' && *p <= '9'; p++) {
        whole = whole * 10 + (*p - '0');
        if (whole > MAX_TENTHS / 10) return -1;
    }
    if (*p == '.') {
        p++;
        if (*p < '0' || *p > '9') return -1;
        tenth = *p++ - '0';
        while (*p >= '0' && *p <= '9') p++;          /* further digits are ignored */
    }
    if (*p || p == s) return -1;
    long t = whole * 10 + tenth;
    return (t < 1 || t > MAX_TENTHS) ? -1 : t;
}

/* Join argv[0..n) with single spaces into one malloc'ed string for sh -c. */
static char *join(char **argv, int n) {
    size_t len = 0;
    for (int i = 0; i < n; i++) {
        size_t l = strlen(argv[i]);
        if (l > (size_t)-1 - len - 2) return NULL;
        len += l + 1;
    }
    char *s = malloc(len + 1), *p = s;
    if (!s) return NULL;
    for (int i = 0; i < n; i++) {
        size_t l = strlen(argv[i]);
        memcpy(p, argv[i], l);
        p += l;
        if (i + 1 < n) *p++ = ' ';
    }
    *p = 0;
    return s;
}

int main(int argc, char **argv) {
    long tenths = 20;
    int header = 1, i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (!strcmp(argv[i], "--")) { i++; break; }
        if (!strcmp(argv[i], "--help")) { printf("usage: watch [-n SECONDS] [-t] COMMAND [ARG...]\n"); return 0; }
        if (!strcmp(argv[i], "-t")) { header = 0; continue; }
        if (!strncmp(argv[i], "-n", 2)) {
            const char *v = argv[i][2] ? argv[i] + 2 : (i + 1 < argc ? argv[++i] : NULL);
            if (!v || (tenths = parse_tenths(v)) < 0) {
                fprintf(stderr, "watch: -n needs a number of seconds from 0.1 to 86400\n");
                return 2;
            }
            continue;
        }
        fprintf(stderr, "watch: unknown option %s\n", argv[i]);
        return usage();
    }
    if (i >= argc) return usage();
    char *cmd = join(argv + i, argc - i);
    if (!cmd) { fprintf(stderr, "watch: out of memory\n"); return 1; }

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;                         /* no SA_RESTART: sleep and wait return */
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    while (!stop) {
        fputs("\033[H\033[2J", stdout);                /* cursor home, clear the screen */
        if (header) {
            char when[32] = "";
            time_t now = time(NULL);
            struct tm tm;
            if (localtime_r(&now, &tm)) strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", &tm);
            printf("Every %ld.%lds: %.50s%s    %s\n\n", tenths / 10, tenths % 10, cmd,
                   strlen(cmd) > 50 ? "..." : "", when);
        }
        fflush(stdout);
        pid_t pid = fork();
        if (pid < 0) { perror("watch: fork"); free(cmd); return 1; }
        if (pid == 0) {
            signal(SIGINT, SIG_DFL);
            signal(SIGTERM, SIG_DFL);
            execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
            fprintf(stderr, "watch: /bin/sh: %s\n", strerror(errno));
            _exit(127);
        }
        int st;
        while (waitpid(pid, &st, 0) < 0) {
            if (errno != EINTR) break;
            /* Ctrl+C reached the command too (same foreground group): keep waiting for it. */
        }
        if (stop) break;
        if (WIFEXITED(st) && WEXITSTATUS(st) == 127) { free(cmd); return 1; }
        struct timespec ts = { tenths / 10, (tenths % 10) * 100000000L };
        nanosleep(&ts, NULL);                          /* a signal ends it early; stop is set */
    }
    putchar('\n');
    free(cmd);
    return 0;
}
