/* Wrappers for kern36's tracing system calls (user/include/k36_trace.h, docs/tracing.md). */
#include <k36_trace.h>
#include "internal.h"

long k36_trace_ctl(int op, void *arg, long val) {
    return __sys_ret(__sc3(SYS_k36_trace_ctl, op, arg, val));
}

long k36_trace_read(struct k36_trace_event *buf, long max, long timeout_ms) {
    return __sys_ret(__sc3(SYS_k36_trace_read, buf, max, timeout_ms));
}
