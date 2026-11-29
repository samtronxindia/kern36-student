/* Lab 6 (locks and condition variables): what you write in kernel/labs/lab6_sync.c and
 * what the tests (kernel/labs/lab6_test.c) call. Read labs/lab6/handout.md. */
#ifndef KERNEL_LAB6_H
#define KERNEL_LAB6_H
#include <stdint.h>
#include <kernel/sched.h>

/* ---- part 1: the shared counter ---- */
extern volatile long lab6_counter;        /* the shared variable */
extern struct mutex lab6_counter_lock;    /* the lock that should protect it */
/* Body of each counter thread: adds 1 to lab6_counter `loops` times
 * (arg = (void *)loops). The tests start several of these at once. */
void lab6_counter_thread(void *arg);

/* "The timer may interrupt us here." When the tests switch preemption injection on, this
 * gives the CPU to another thread now and then, so a race shows up on every run instead
 * of once in a while. Otherwise it does nothing. */
void lab6_preempt_point(void);
#endif
