/* Wrappers for the system calls added by the labs (user/include/k36_labs.h).
 *
 * Lab 3 worked example, place 3 of 5: a wrapper puts the system call number and the
 * arguments into the registers the kernel expects (__scN, see internal.h: RAX = number,
 * RDI, RSI, RDX = arguments 1-3) and executes the `syscall` instruction; __sys_ret turns a
 * negative result (-errno) into errno and -1, as every C library function does. */
#include <k36_labs.h>
#include "internal.h"

long k36_uptime_ms(void) { return __sys_ret(__sc0(SYS_k36_uptime_ms)); }
long k36_getprocname(int pid, char *buf, size_t len) { return __sys_ret(__sc3(SYS_k36_getprocname, pid, buf, len)); }
long k36_syscount(void) { return __sys_ret(__sc0(SYS_k36_syscount)); }
long k36_schedtrace(int op, struct k36_sched_seg *buf, long n) { return __sys_ret(__sc3(SYS_k36_schedtrace, op, buf, n)); }
