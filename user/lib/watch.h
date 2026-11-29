/* watch - what every kern36 event viewer has in common (narrate, schedwatch, procwatch,
 * and the viewers of the memory and I/O areas): the command line for choosing what to
 * watch, the tracing session, the read loop, and the pacing keys.
 *
 * A viewer fills in a struct watch_opts, lets watch_getopt() parse the common options,
 * and calls watch_run() with a function that is called once per event:
 *
 *     static int on_event(const struct k36_trace_event *e, void *arg) {
 *         char line[512];
 *         if (tracefmt_sched(e, line, sizeof line, 0)) watch_printf("%s\n", line);
 *         return 0;                              // nonzero: stop watching
 *     }
 *     int main(int argc, char **argv) {
 *         struct watch_opts o;
 *         watch_init(&o, "myview", K36TR_M_SCHED);
 *         if (watch_getopt(&o, argc, argv, "", NULL, NULL) < 0) { usage(); return 2; }
 *         return watch_run(&o, on_event, NULL);
 *     }
 *
 * Common options (watch_usage() prints them):
 *   CMD [ARG...]   run CMD and watch it and its children (the default)
 *   -p PID         watch a running process (and the children it creates from now on)
 *   -a             watch the whole system (root); with system_cmd_ok, -a CMD runs CMD
 *                  and watches the whole system until CMD ends
 *   -s MS          slow motion: hold the system MS ms after each paced event
 *   -S             start in step mode: hold after each paced event until a key
 *   -o FILE        also write every line to FILE
 *   -d SECONDS     stop after this long
 *   -v             more detail (o->verbose)
 * Keys while watching (when standard input is a terminal; docs/observing.md):
 *   SPACE pause / resume    s or ENTER  one step    +  faster    -  slower    q  quit
 * Ctrl+C stops pacing at once and ends the viewer (CMD gets the Ctrl+C too).
 *
 * The kernel side of pacing is k36_trace_ctl ops 7-15 (user/include/k36_trace.h,
 * docs/tracing.md section 12). */
#ifndef WATCH_H
#define WATCH_H
#include <stdint.h>
#include "../include/k36_trace.h"

struct watch_opts {
    const char *prog;       /* name for messages ("narrate") */
    uint32_t mask;          /* K36TR_M_* to record */
    uint64_t pace_kinds;    /* kinds paced by -s, -S and the keys (bit k = kind k; 0 = all) */
    int pid;                /* -p */
    int system;             /* -a */
    char **cmd;             /* CMD ARG... (NULL-terminated), or NULL */
    int follow;             /* also watch children (default 1) */
    int slow_ms;            /* -s (0 = full speed) */
    int step;               /* -S */
    const char *log_path;   /* -o */
    int seconds;            /* -d (0 = until the end) */
    int verbose;            /* -v */
    int keys;               /* read the pacing keys: -1 = if stdin is a terminal (default) */
    int quiet;              /* no summary line on stderr at the end */
    int no_cmd_ok;          /* without CMD, -p or -a: watch the whole system (else usage) */
    int system_cmd_ok;      /* -a CMD is allowed: watch the whole system while CMD runs */
};

/* The function watch_run calls for every event, oldest first; nonzero ends watching.
 * PACE_HOLD and PACE_RELEASE events are handled by watch.c and not passed on unless
 * o->verbose. */
typedef int (*watch_fn)(const struct k36_trace_event *e, void *arg);

void watch_init(struct watch_opts *o, const char *prog, uint32_t mask);

/* Parse argv: the common options above, and the viewer's own letters in `own` (getopt
 * syntax, e.g. "bk:"), which are passed to own_fn(c, optarg, arg). Sets o->cmd to the
 * first non-option argument. Returns 0, or -1 for a usage error (message printed). */
int watch_getopt(struct watch_opts *o, int argc, char **argv, const char *own,
                 int (*own_fn)(int c, const char *optarg, void *arg), void *arg);
void watch_usage(void);     /* the common options, for the viewer's usage message */

/* Start the session (and CMD), read events until the command and every traced child
 * ended, the process is gone (-p), -d is over, q or Ctrl+C. Returns the exit status for
 * the viewer: CMD's status, 0, or 1 if the session could not start (message printed). */
int watch_run(struct watch_opts *o, watch_fn fn, void *arg);

/* Output that goes to stdout and to the -o file. */
void watch_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void watch_flush(void);

/* The name of pid as last seen in an event, or from the process list; "" if unknown. */
const char *watch_comm(int pid);

/* An event's time with all holds (pacing) taken out: the "scheduler's clock", ns since
 * the session started. Use it for durations shown to students. */
uint64_t watch_time_ns(const struct k36_trace_event *e);

int watch_self(void);              /* the viewer's own pid (never traced) */
void watch_stop(void);             /* end watch_run after the current event */
int watch_cmd_pid(void);           /* the pid of CMD (0 if none) */
#endif
