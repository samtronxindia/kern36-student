/* sched-convoy - why FIFO hurts short jobs: the convoy effect
 *
 * What it shows: three CPU-bound jobs arrive at the same moment, the long one first:
 * A needs 300 ms of CPU, B and C 20 ms each. Under FIFO (first come, first served) B and C
 * wait behind A for 300 ms although they need almost nothing: their turnaround times are
 * about 320 and 340 ms, the average about 320 ms. Under round robin they finish within
 * the first 60 ms; under SJF (try "-r": the short jobs first) the average drops to ~120 ms.
 * OSTEP chapter 7 (7.3 "First In, First Out", 7.4 SJF, 7.7 round robin).
 *
 * Run it under (as root, the policy can be switched at run time):
 *     schedwatch -P fifo,rr /usr/demo/sched-convoy        (or: demo sched-convoy)
 *     schedwatch -S /usr/demo/sched-convoy           one scheduling decision per key
 * or boot with sched=fifo and run `schedwatch /usr/demo/sched-convoy`.
 * What to point at: under fifo the rows of B and C are blank (only "...." = waiting in the
 * ready queue) while A runs; the turnaround column of the totals; the average.
 *
 *     sched-convoy [-r] [LONG [SHORT]]      default 300 and 20 ms; -r: short jobs first */
#include "demo.h"

static int job(char **argv) {
    demo_burn(atol(argv[0]));
    demo_done(argv[1]);
    return 0;
}

int main(int argc, char **argv) {
    DEMO_JOB_DISPATCH(argc, argv, job);
    demo_init(argc, argv, "sched-convoy");
    int a = 1, reverse = 0;
    if (a < argc && !strcmp(argv[a], "-r")) { reverse = 1; a++; }
    const char *lng = a < argc ? argv[a++] : "300";
    const char *shrt = a < argc ? argv[a++] : "20";
    printf("sched-convoy: A needs %s ms of CPU, B and C %s ms each; they arrive in the order %s\n",
           lng, shrt, reverse ? "B C A" : "A B C");
    demo_clock_start();
    if (!reverse) demo_spawn("A", job, lng, "A");
    demo_spawn("B", job, shrt, "B");
    demo_spawn("C", job, shrt, "C");
    if (reverse) demo_spawn("A", job, lng, "A");
    demo_wait_all();
    demo_average("turnaround");
    return 0;
}
