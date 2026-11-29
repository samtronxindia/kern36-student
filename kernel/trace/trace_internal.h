/* Shared between the files of the trace core (kernel/trace/). Not for other subsystems:
 * they use the hooks in <kernel/trace.h>. */
#ifndef KERNEL_TRACE_INTERNAL_H
#define KERNEL_TRACE_INTERNAL_H
#include <stdint.h>

struct k36_trace_event;
struct proc;

/* trace.c */
void trace_emit(struct k36_trace_event *e);            /* any context; fills ts_ns and seq */
void trace_fill_header(struct k36_trace_event *e, int kind, const struct proc *p, int cpl);
int trace_is_traced(const struct proc *p);              /* never the session's owner */
int trace_wants(uint32_t maskbits);                     /* session on and all bits in the mask */
struct proc *trace_owner(void);                         /* NULL when no session runs */
uint64_t trace_start_ns(void);                          /* when the session started */
int trace_mode_system(void);
uint64_t trace_sched_clock(void);                       /* timer_ns() minus held time */

/* trace_sched.c */
void trace_sched_session_start(void);                   /* START, IF=0 */
void trace_proc_fork_event(struct proc *parent, struct proc *child);
void trace_proc_exit_event(struct proc *p, int status);
#endif
