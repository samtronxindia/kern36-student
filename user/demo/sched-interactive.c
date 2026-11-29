/* sched-interactive - MLFQ: an interactive job stays responsive
 *
 * What it shows: two CPU hogs (hog1, hog2) and an "editor" that computes 1 ms and then
 * waits 30 ms for the user, over and over, for about 1.5 s. Under sched=mlfq (3 levels,
 * slices 10/20/40 ms, allotments 50/100 ms, a priority boost every second) the hogs use up
 * their allotment and sink to level 1, then level 2; the editor uses about 30 ms of CPU a
 * second, never its 50 ms allotment between two boosts, and stays on top, so it runs as soon as it wakes. Once a second
 * the boost lifts the hogs back to level 0 and they sink again. Under rr the editor waits
 * behind both hogs (up to two time slices) after every wake-up.
 * OSTEP chapter 8 (rules 1-5; 8.3 "attempt #2", 8.4 the priority boost).
 *
 * Run it under:  narrate -k run,prio /usr/demo/sched-interactive     (boot with sched=mlfq,
 *                or as root: schedwatch -P mlfq,rr /usr/demo/sched-interactive)
 * What to point at: the "moves down to level" lines for the hogs and none for the editor;
 * the boost lines once a second; the editor's delays printed at the end.
 *
 *     sched-interactive [MS]           how long the editor runs (default 1500 ms) */
#include "demo.h"

static int job(char **argv) {
    long total = atol(argv[1]);
    if (!strcmp(argv[0], "hog")) { demo_burn(total); return 0; }
    long end = demo_now_ms() + total, late_sum = 0, late_max = 0, n = 0;
    while (demo_now_ms() < end) {
        demo_burn(1);
        long before = demo_now_ms();
        demo_sleep(30);
        long late = demo_now_ms() - before - 30;
        if (late < 0) late = 0;
        late_sum += late;
        if (late > late_max) late_max = late;
        n++;
    }
    printf("  editor: %ld wake-ups, on average %ld ms late, at worst %ld ms\n", n, n ? late_sum / n : 0,
           late_max);
    return 0;
}

int main(int argc, char **argv) {
    DEMO_JOB_DISPATCH(argc, argv, job);
    demo_init(argc, argv, "sched-interactive");
    char ms[16], hog_ms[16];
    long t = argc > 1 ? atol(argv[1]) : 1500;
    if (t < 100) t = 100;
    snprintf(ms, sizeof ms, "%ld", t);
    snprintf(hog_ms, sizeof hog_ms, "%ld", t / 2);
    printf("sched-interactive: hog1 and hog2 compute %s ms each; the editor computes 1 ms and waits "
           "30 ms, for %s ms\n", hog_ms, ms);
    demo_spawn("hog1", job, "hog", hog_ms);
    demo_spawn("hog2", job, "hog", hog_ms);
    demo_spawn("editor", job, "editor", ms);
    demo_wait_all();
    return 0;
}
