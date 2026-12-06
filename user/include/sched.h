/* sched.h - scheduling calls (kern36 has one CPU and the policy is chosen at boot, see
 * docs/process.md). */
#ifndef _SCHED_H
#define _SCHED_H
#include <sys/types.h>
int sched_yield(void);              /* let another runnable thread or process have the CPU */
#endif
