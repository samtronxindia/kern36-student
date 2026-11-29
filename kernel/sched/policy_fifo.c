/* First In, First Out scheduling policy (OSTEP chapter 7.3), selected with sched=fifo.
 *
 * Idea: run jobs in the order they ARRIVE, and let each one run until it is done (or until
 * it blocks: a job that waits for I/O or sleeps gives up the CPU, and joins the end of the
 * queue again when it becomes runnable). There is NO timer preemption.
 *
 * FIFO is the simplest possible policy and has no switching overhead, but it suffers from
 * the CONVOY EFFECT: a long CPU-bound job at the head of the queue makes every short job
 * behind it wait, so average turnaround and response times can be terrible. On a real
 * interactive system it also means one spinning process freezes everything else (only
 * interrupts still run). Try it: boot with sched=fifo and run a CPU hog.
 *
 * Data structure: one FIFO queue of ready processes. The running process is not on it.
 *
 * LAB 4, part 1 (labs/lab4/handout.md): write fifo_enqueue, fifo_yielded, fifo_pick_next
 * and fifo_tick. Boot your policy with sched=fifo; the system boots with sched=default
 * otherwise, so a bug here cannot stop kern36 from booting. */
#include <kernel/sched_policy.h>

static struct proc_queue ready;

static void fifo_init(void) {
    ready.head = ready.tail = 0;
    ready.count = 0;
}

/* Arrival (a new process, or one that woke up): to the end of the queue. */
static void fifo_enqueue(struct proc *p) {
   /* TODO(lab 4): a job that arrives goes to the TAIL of the ready queue: pq_push(&ready, p) */
   (void)p;
}

/* A job that voluntarily yields goes behind everyone else that is ready (this is also what
 * POSIX SCHED_FIFO does for sched_yield). */
static void fifo_yielded(struct proc *p) {
   /* TODO(lab 4): the job is still runnable; it goes behind everyone else (the tail) */
   (void)p;
}

/* fifo_tick never asks for preemption, so this only runs if the mechanism forces a switch
 * for another reason; keep the job's place at the front so it still runs to completion. */
static void fifo_preempted(struct proc *p) {
    sched_data(p)->next = ready.head;
    ready.head = p;
    if (!ready.tail) ready.tail = p;
    ready.count++;
}

static void fifo_blocked(struct proc *p) { (void)p; }

/* The job that arrived first. */
static struct proc *fifo_pick_next(void) {
   /* TODO(lab 4): remove and return the job at the HEAD of the queue: pq_pop(&ready)
    * (pq_pop returns 0 when the queue is empty; then the idle thread runs) */
   return 0;
}

/* No time slices: the running job keeps the CPU until it finishes or blocks. */
static int fifo_tick(struct proc *running) {
    (void)running;
   /* TODO(lab 4): return 1 to preempt the running job, 0 to let it continue.
    * Which is right for FIFO? */
   return 0;
}

static int fifo_priority(struct proc *p) { (void)p; return 0; }

const struct sched_policy sched_policy_fifo = {
    .name = "fifo",
    .init = fifo_init,
    .enqueue = fifo_enqueue,
    .yielded = fifo_yielded,
    .preempted = fifo_preempted,
    .blocked = fifo_blocked,
    .pick_next = fifo_pick_next,
    .tick = fifo_tick,
    .priority = fifo_priority,
};
