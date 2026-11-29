/* Helpers of the observe-iosync test programs: a tracing session driven from the program
 * itself, so the tests assert on raw events (kinds, order, fields), not on viewer text.
 * Output lines: "IOS <test> OK <what>" or "IOS <test> FAIL <what>". */
#ifndef IOSLIB_H
#define IOSLIB_H
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <k36_trace.h>

#define MAXEV 16384
static int (*keep)(const struct k36_trace_event *);   /* optional: store only events it accepts */
static struct k36_trace_event ev[MAXEV];
static int nev;
static unsigned long lost;
static int failed;

static inline void say(const char *test, int ok, const char *what) {
    printf("IOS %s %s %s\n", test, ok ? "OK" : "FAIL", what);
    if (!ok) failed = 1;
}

static inline int start(int mode, unsigned mask, int flags) {
    struct k36_trace_config c = { (unsigned)mode, mask, (unsigned)flags, 0 };
    nev = 0;
    lost = 0;
    return (int)k36_trace_ctl(K36TR_START, &c, 0);
}

/* Read what is there (waiting up to ms for more). Returns the number of new events. */
static inline int drain(long ms) {
    static struct k36_trace_event buf[256];
    int total = 0;
    for (;;) {
        long n = k36_trace_read(buf, 256, ms);
        if (n <= 0) break;
        for (long i = 0; i < n; i++) {
            if (keep && !keep(&buf[i])) continue;
            if (nev < MAXEV) ev[nev++] = buf[i];
            else lost++;
        }
        total += (int)n;
        ms = 0;
    }
    return total;
}

/* Wait for a child while collecting events. */
static inline int reap(pid_t kid) {
    int st;
    for (;;) {
        drain(20);
        if (waitpid(kid, &st, WNOHANG) == kid) break;
    }
    drain(0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128;
}

static inline void stop(void) {
    k36_trace_ctl(K36TR_STOP, NULL, 0);
    drain(0);
}

/* index of the first event i >= from satisfying kind (and pid if > 0), or -1 */
static inline int find(int from, int kind, int pid) {
    for (int i = from; i < nev; i++)
        if (ev[i].kind == kind && (pid <= 0 || ev[i].pid == pid)) return i;
    return -1;
}
#endif
