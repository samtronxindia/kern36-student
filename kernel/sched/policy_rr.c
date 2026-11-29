/* Round-Robin scheduling policy (OSTEP chapter 7.7), selected with sched=rr.
 *
 * Idea: instead of running a job to completion, run each job for a fixed TIME SLICE
 * (also called a scheduling quantum), then switch to the next job in the ready queue, and
 * keep cycling. RR is FAIR and has a good RESPONSE TIME (a newly runnable job waits at most
 * (number of ready jobs) x (time slice)), at the price of a poor TURNAROUND TIME compared to
 * running jobs to completion.
 *
 * The choice of time slice is a trade-off: shorter slices make the system more responsive,
 * but every switch costs time (saving/restoring registers, a CR3 reload that flushes the
 * TLB, cold caches), so too short a slice wastes the CPU on switching ("amortization").
 * 10 ms is a classic value.
 *
 * Data structure: one FIFO queue of ready processes. The running process is not on it.
 *
 * LAB 4, part 2 (labs/lab4/handout.md): write rr_enqueue, rr_yielded, rr_preempted,
 * rr_pick_next and rr_tick. Test with sched=rr. (kern36 itself boots with sched=default, a
 * separate, prebuilt round robin, so a bug here cannot stop the system from booting.) */
#include <kernel/sched_policy.h>

#define RR_SLICE_MS 10          /* the time slice, in timer ticks (1 tick = 1 ms) */

static struct proc_queue ready;

static void rr_init(void) {
    ready.head = ready.tail = 0;
    ready.count = 0;
}

/* A new or woken job joins the END of the queue with a full time slice. */
static void rr_enqueue(struct proc *p) {
   /* TODO(lab 4): give p a full time slice (sched_data(p)->slice_left = RR_SLICE_MS),
    * then append it to the ready queue (pq_push) */
   (void)p;
}

/* Giving up the CPU early (sched_yield) or being preempted at the end of the slice is
 * treated the same way: back to the end of the line, with a fresh slice. */
static void rr_yielded(struct proc *p) {
   /* TODO(lab 4): back to the end of the line with a fresh slice */
   (void)p;
}
static void rr_preempted(struct proc *p) {
   /* TODO(lab 4): the same */
   (void)p;
}

/* A job that blocks (waits for I/O, sleeps) simply is not on the queue until it wakes. */
static void rr_blocked(struct proc *p) { (void)p; }

/* Run the job at the head of the queue. */
static struct proc *rr_pick_next(void) {
   /* TODO(lab 4): remove and return the head of the queue (0 if it is empty) */
   return 0;
}

/* Called on every timer tick for the running job. When its slice is used up and someone
 * else is waiting, ask the mechanism to preempt it. If nobody else is ready, it may simply
 * keep the CPU for another slice: switching to yourself would be pure overhead. */
static int rr_tick(struct proc *running) {
   /* TODO(lab 4), pseudo-code from the lecture:
    *   sd = sched_data(running)
    *   sd->slice_left = sd->slice_left - 1          (one more millisecond used)
    *   if sd->slice_left > 0: return 0              (slice not over: keep running)
    *   sd->slice_left = RR_SLICE_MS                 (slice over: start a new one)
    *   return 1 if another job is ready (ready.count > 0), else 0 */
   (void)running;
   return 0;
}

/* Every job has the same priority under RR. */
static int rr_priority(struct proc *p) { (void)p; return 0; }

const struct sched_policy sched_policy_rr = {
    .name = "rr",
    .init = rr_init,
    .enqueue = rr_enqueue,
    .yielded = rr_yielded,
    .preempted = rr_preempted,
    .blocked = rr_blocked,
    .pick_next = rr_pick_next,
    .tick = rr_tick,
    .priority = rr_priority,
};
