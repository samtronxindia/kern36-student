/* sched-cpu-io - a CPU-bound and an I/O-bound job share the CPU
 *
 * What it shows: "cpu" computes for 400 ms without ever blocking. "io" behaves like an
 * interactive program: it computes 1 ms, then waits 9 ms (as if for the disk or a key),
 * 30 times. Each time io wakes up it should get the CPU quickly. Under FIFO it waits until
 * cpu has finished (hundreds of ms late); under round robin it waits up to one time slice
 * (10 ms) behind cpu; under MLFQ it stays at the top priority level and runs at once,
 * because cpu has used up its allotment and moved down. The demo prints io's average and
 * worst delay after waking up.
 * OSTEP chapter 7.8 ("Incorporating I/O") and chapter 8 (MLFQ rules 1, 4).
 *
 * Run it under:  schedwatch -P fifo,rr,mlfq /usr/demo/sched-cpu-io     (root)
 *                narrate -k sched /usr/demo/sched-cpu-io
 * What to point at: io's "wakes up" lines and how soon "io runs" follows; the "late" numbers
 * at the end; under mlfq the line where cpu moves down a level.
 *
 *     sched-cpu-io [CPU_MS [ROUNDS]]          default 400 ms and 30 rounds */
#include "demo.h"

static int job(char **argv) {
    if (!strcmp(argv[0], "cpu")) { demo_burn(atol(argv[1])); demo_done("cpu"); return 0; }
    int rounds = atoi(argv[1]);
    long late_sum = 0, late_max = 0;
    for (int i = 0; i < rounds; i++) {
        demo_burn(1);
        long before = demo_now_ms();
        demo_sleep(9);
        long late = demo_now_ms() - before - 9;     /* how long after its wake-up time it ran */
        if (late < 0) late = 0;
        late_sum += late;
        if (late > late_max) late_max = late;
    }
    demo_done("io");
    printf("  io: woke up %d times, on average %ld ms late, at worst %ld ms late\n", rounds,
           late_sum / rounds, late_max);
    return 0;
}

int main(int argc, char **argv) {
    DEMO_JOB_DISPATCH(argc, argv, job);
    demo_init(argc, argv, "sched-cpu-io");
    const char *cpu_ms = argc > 1 ? argv[1] : "400";
    const char *rounds = argc > 2 ? argv[2] : "30";
    printf("sched-cpu-io: cpu computes %s ms; io computes 1 ms and sleeps 9 ms, %s times\n", cpu_ms, rounds);
    demo_clock_start();
    demo_spawn("cpu", job, "cpu", cpu_ms);
    demo_spawn("io", job, "io", rounds);
    demo_wait_all();
    return 0;
}
