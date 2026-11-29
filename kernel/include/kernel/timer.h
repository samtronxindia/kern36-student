/* Timekeeping. Implemented by KERNEL CORE. */
#ifndef KERNEL_TIMER_H
#define KERNEL_TIMER_H
#include <stdint.h>
#define TIMER_HZ 1000
void timer_init(void);            /* calibrate (HPET or PIT) and start a periodic LAPIC tick */
uint64_t timer_ticks(void);       /* ticks since timer_init, TIMER_HZ per second */
uint64_t timer_ns(void);          /* monotonic nanoseconds (best available resolution) */
void timer_sleep_ms(uint64_t ms); /* needs interrupts enabled */
void timer_udelay(uint64_t us);   /* busy-wait; works with interrupts off after timer_init */
#endif
