/* Multi-Level Feedback Queue scheduling policy (OSTEP chapter 8), selected with sched=mlfq.
 *
 * Goal: good TURNAROUND time for short jobs (like SJF) and good RESPONSE time for
 * interactive jobs (like RR), WITHOUT knowing in advance how long a job will run. MLFQ
 * learns from each job's past behaviour ("feedback"):
 *
 *   Rule 1: If Priority(A) > Priority(B), A runs (B doesn't).
 *   Rule 2: If Priority(A) = Priority(B), A and B run in round-robin fashion using the
 *           time slice (quantum length) of their queue.
 *   Rule 3: When a job enters the system, it is placed at the highest priority (the
 *           topmost queue).
 *   Rule 4: Once a job uses up its time allotment at a given level (regardless of how many
 *           times it has given up the CPU), its priority is reduced (it moves down one
 *           queue).
 *   Rule 5: After some time period S, move all the jobs in the system to the topmost
 *           queue (the PRIORITY BOOST: no starvation, and a job that became interactive
 *           gets a second chance).
 *
 * Level 0 is the highest priority. A CPU hog sinks to the bottom queue within a few tens
 * of milliseconds; a job that mostly sleeps (an editor, a shell) uses its allotment slowly
 * and stays on top. Rule 4 counts ALL CPU time at a level, so a job cannot game the
 * scheduler by yielding just before its slice ends.
 *
 * LAB 4 stretch (labs/lab4/handout.md): write mlfq_pick_next, boost and mlfq_tick (the
 * bookkeeping helpers catch_up and put are given). Test with sched=mlfq. */
#include <kernel/sched_policy.h>

#define MLFQ_LEVELS 3
/* Time slice per level, in ticks (1 tick = 1 ms): longer slices for lower priorities. */
static const int quantum[MLFQ_LEVELS]   = { 10, 20, 40 };
/* Allotment per level (Rule 4); the bottom level keeps its jobs forever (until a boost). */
static const int allotment[MLFQ_LEVELS] = { 50, 100, 0 };
#define MLFQ_BOOST_MS 1000      /* S in Rule 5 */

static struct proc_queue queue[MLFQ_LEVELS];
static uint64_t boost_gen = 1;  /* counts boosts; a job with an older value was not boosted yet */
static uint64_t last_boost;

static void mlfq_init(void) {
    for (int l = 0; l < MLFQ_LEVELS; l++) queue[l] = (struct proc_queue){ 0, 0, 0 };
    last_boost = timer_ticks();
}

/* Apply a boost the job missed (it was sleeping or running when the boost happened), and
 * Rule 3 for brand-new jobs (their sched_data is all zero: boost_seen 0 < boost_gen). */
static void catch_up(struct sched_data *sd) {
    if (sd->boost_seen == boost_gen) return;
    sd->boost_seen = boost_gen;
    sd->level = 0;
    sd->allot_used = 0;
    sd->slice_left = quantum[0];
}

static void put(struct proc *p) {
    struct sched_data *sd = sched_data(p);
    catch_up(sd);
    if (sd->slice_left <= 0) sd->slice_left = quantum[sd->level];
    pq_push(&queue[sd->level], p);
}

static void mlfq_enqueue(struct proc *p) { put(p); }
static void mlfq_preempted(struct proc *p) { put(p); }
/* Yielding gives the rest of the slice away (but NOT the allotment already used: Rule 4). */
static void mlfq_yielded(struct proc *p) { sched_data(p)->slice_left = 0; put(p); }
static void mlfq_blocked(struct proc *p) { sched_data(p)->slice_left = 0; }

/* Rules 1 and 2: the head of the highest-priority non-empty queue. */
static struct proc *mlfq_pick_next(void) {
   /* TODO(lab 4 stretch), Rules 1 and 2: for l = 0 (highest) .. MLFQ_LEVELS-1:
    *   if queue[l] is not empty: return pq_pop(&queue[l]).   Nothing ready: return 0 */
   return 0;
}

/* Rule 5: everyone back to the top. Queued jobs move now; jobs that are sleeping or
 * running notice the new boost_gen in catch_up(). */
static void boost(void) {
   /* TODO(lab 4 stretch), Rule 5: boost_gen++ (so that catch_up() resets every job that
    * is not on a queue right now, when it next comes by), then move every job in
    * queues 1 .. MLFQ_LEVELS-1 back up: while ((p = pq_pop(&queue[l]))) put(p);
    * (put() calls catch_up(), which sets the level to 0) */
}

static int mlfq_tick(struct proc *running) {
   /* TODO(lab 4 stretch), in this order:
    *   Rule 5: if timer_ticks() - last_boost >= MLFQ_BOOST_MS: last_boost = timer_ticks(); boost()
    *   catch_up(sd)                (the running job may have missed a boost)
    *   sd->allot_used++; sd->slice_left--
    *   Rule 4: if allotment[sd->level] != 0 and allot_used >= allotment[level]:
    *           level++, allot_used = 0, slice_left = quantum[new level]; return 1
    *   Rule 1: if any queue above sd->level is not empty: return 1
    *   Rule 2: if slice_left <= 0: slice_left = quantum[level];
    *           return 1 if queue[level] is not empty, else 0
    *   return 0 */
   (void)running; (void)boost; (void)allotment;   /* remove this line when you are done */
   return 0;
}

static int mlfq_priority(struct proc *p) {
    struct sched_data *sd = sched_data(p);
    return sd->boost_seen == boost_gen ? sd->level : 0;
}

const struct sched_policy sched_policy_mlfq = {
    .name = "mlfq",
    .init = mlfq_init,
    .enqueue = mlfq_enqueue,
    .yielded = mlfq_yielded,
    .preempted = mlfq_preempted,
    .blocked = mlfq_blocked,
    .pick_next = mlfq_pick_next,
    .tick = mlfq_tick,
    .priority = mlfq_priority,
};
