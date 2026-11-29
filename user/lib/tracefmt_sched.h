/* tracefmt_sched - scheduling, process and pacing events (kinds 16-31 of
 * user/include/k36_trace.h) as plain sentences for a class that sees them for the first
 * time:
 *     pid 23 (spin) is now running on the CPU; 2 others are ready: 24 (spin), 18 (sh)
 *     pid 23 (spin) used up its 10 ms time slice and goes to the back of the ready queue
 *     pid 18 (sh) is blocked: waiting for its child 23 to exit
 * Plain C with only snprintf/string.h, like tracefmt.c, so a host unit test can compile it
 * (kernel/tests/observe-sched/host/). */
#ifndef TRACEFMT_SCHED_H
#define TRACEFMT_SCHED_H
#include <stddef.h>
#include "../include/k36_trace.h"

/* One event as a sentence (no newline) into out. Returns its length, or 0 if the kind is
 * not one of kinds 16-31. verbose adds the numbers a lecture usually skips (how long it
 * ran, CPU time, the policy name, the system call). */
int tracefmt_sched(const struct k36_trace_event *ev, char *out, size_t cap, int verbose);

/* Names for the pids in a SCHED_RUN ready list (and for parents, children): the viewer
 * remembers the names it has seen (watch_comm in watch.c). NULL or an empty string from
 * fn: the pid is printed alone. */
void tracefmt_sched_set_namer(const char *(*fn)(int pid));
/* fn returns the pid of the command the viewer started (watch_cmd_pid), or 0: the first exec of
 * that pid is then told as "the viewer starts PROGRAM as pid N". */
void tracefmt_sched_set_starter(int (*fn)(void));

/* Words for the codes: "waiting for keyboard input", "its sleep is over", ... */
const char *tfs_wait_what(int waited);      /* K36TR_WAIT_*: "keyboard input" */
const char *tfs_stop_why(int why);          /* K36TR_STOP_*: "preempted", "blocked" ... */
const char *tfs_kind_name(int kind);        /* "ready", "run", "stop", "fork", ... or NULL */

/* The other areas' formatters, same contract: length, or 0 if the kind is not theirs
 * (user/lib/tracefmt_vm.c, user/lib/tracefmt_iosync.c). */
int tracefmt_vm(const struct k36_trace_event *ev, char *out, size_t cap, int verbose);
int tracefmt_iosync(const struct k36_trace_event *ev, char *out, size_t cap, int verbose);
#endif
