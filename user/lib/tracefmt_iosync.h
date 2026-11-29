/* tracefmt_iosync - kern36 trace events of the concurrency and persistence block (locks,
 * condition variables, pipes, disk requests, the K36FS journal; kinds 48-63 of
 * user/include/k36_trace.h) as plain-language sentences. Used by lockwatch and iowatch and,
 * for every kind, by the general viewer narrate. Plain C with snprintf only, so the host
 * unit test (kernel/tests/observe-iosync/host/) compiles it with the host compiler. */
#ifndef TRACEFMT_IOSYNC_H
#define TRACEFMT_IOSYNC_H
#include <stddef.h>
#include <stdint.h>
#include "../include/k36_trace.h"

/* One sentence for the event, WITHOUT timestamp, starting with the actor ("cat(14) takes
 * lock "pipe 3 lock""). Returns its length, 0 if the kind is not one of kinds 48-63 (then
 * out is untouched). verbose adds addresses and raw numbers. */
int tracefmt_iosync(const struct k36_trace_event *ev, char *out, size_t cap, int verbose);

/* Optional: a function that names a pid ("cat" for 14). With one, sentences say cat(14)
 * where the event only carries a number. NULL (the default) prints "pid 14". */
void tracefmt_iosync_namer(const char *(*pid_name)(int pid));

/* Helpers the viewers share. */
/* "123 us", "4.5 ms", "2.10 s" */
void tfio_duration(char *buf, size_t cap, uint64_t ns);
/* The lock / condition variable / pipe name of a SYNC event: the kernel's name, or
 * "lock 0x....". */
void tfio_sync_name(char *buf, size_t cap, const struct k36_trace_event *ev);
/* "read"/"write"/"flush" and "4 KiB" style size of a block request. */
const char *tfio_blk_op(int op);
void tfio_bytes(char *buf, size_t cap, uint64_t bytes);
#endif
