#ifndef KFS_KERNEL /* user-space test: empty in the kernel build (see wrap.sh) */
/* Scheduling-policy trace test (argv[1] = policy that the kernel was booted with).
 *  fifo: three CPU-bound jobs run to completion in arrival order: AAAA...BBBB...CCCC
 *  rr:   they alternate (many switches between letters)
 *  mlfq: a CPU hog sinks to the lowest priority while an interactive job (sleeps a lot)
 *        stays at the top and is woken promptly despite the hog. */
#include "tlib.h"

struct shared { volatile int idx; volatile int stop; char trace[4000]; };
static struct shared *sh;
static long loops_per_ms;

static void burn_ms(long ms) { for (volatile long i = 0; i < ms * loops_per_ms; i++) ; }

static void job(char letter, int steps) {
    for (int k = 0; k < steps; k++) {
        burn_ms(3);
        int i = __atomic_fetch_add(&sh->idx, 1, __ATOMIC_SEQ_CST);
        if (i < (int)sizeof sh->trace - 1) sh->trace[i] = letter;
    }
    t_exit(0);
}

static int transitions(void) {
    int n = 0;
    for (int i = 1; i < sh->idx && sh->trace[i]; i++) if (sh->trace[i] != sh->trace[i - 1]) n++;
    return n;
}

static int prio_of(long pid) {
    struct k36_procinfo pi;
    for (int i = 0; sc2(SYS_k36_procinfo, i, &pi) == 0; i++) if (pi.pid == pid) return pi.priority;
    return -1;
}

static void three_jobs(void) {
    sh->idx = 0;
    memset(sh->trace, 0, sizeof sh->trace);
    long pids[3];
    for (int j = 0; j < 3; j++) {
        pids[j] = t_fork();
        if (pids[j] == 0) job((char)('A' + j), 20);
    }
    for (int j = 0; j < 3; j++) { int st; t_wait4(pids[j], &st, 0); }
    sh->trace[sh->idx < 3999 ? sh->idx : 3999] = 0;
    tprintf("  trace: %s\n", sh->trace);
}

#define SAMPLES 50
#define INTER_ROUNDS 170

int main(int argc, char **argv) {
    const char *policy = argc > 1 ? argv[1] : "rr";
    sh = t_mmap(0, sizeof *sh, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS);
    /* calibrate the busy loop */
    long t0 = now_us();
    for (volatile long i = 0; i < 2000000; i++) ;
    long us = now_us() - t0;
    loops_per_ms = 2000000L * 1000 / (us ? us : 1);
    tprintf("  policy %s, %ld loops/ms\n", policy, loops_per_ms);

    if (!strcmp(policy, "fifo")) {
        three_jobs();
        CHECKEQ(transitions(), 2);
        CHECK(sh->trace[0] == 'A' && sh->trace[20] == 'B' && sh->trace[40] == 'C');
    } else if (!strcmp(policy, "rr")) {
        three_jobs();
        int t = transitions();
        tprintf("  %d switches between jobs\n", t);
        CHECK(t >= 10);
        CHECKEQ(prio_of(t_getpid()), 0);
    } else if (!strcmp(policy, "mlfq")) {
        /* hog: spins; interactive: sleeps 10 ms, works ~0.2 ms, measures its wake-up delay */
        sh->idx = 0;
        long hog = t_fork();
        if (hog == 0) for (;;) ;
        long inter = t_fork();
        if (inter == 0) {
            long worst = 0, total = 0;
            for (int k = 0; k < INTER_ROUNDS; k++) {     /* about 1.8 s: outlives the sampling below */
                long a = now_us();
                sleep_ms(10);
                long late = now_us() - a - 10000;
                if (k >= 5) { total += late; if (late > worst) worst = late; }
                burn_ms(0);
                for (volatile int i = 0; i < loops_per_ms / 5; i++) ;
            }
            ((volatile long *)sh->trace)[0] = worst;
            ((volatile long *)sh->trace)[1] = total / (INTER_ROUNDS - 5);
            t_exit(0);
        }
        /* Sample the priorities for 1.25 s: longer than the boost period (1000 ms, Rule 5), so
         * the window always holds at least one boost. A boost lifts the hog to the top for the
         * 150 ms it needs to sink again (50 ms at level 0, 100 ms at level 1), so with at most
         * two boosts in the window at least 34 of the 50 samples find it at the bottom; the
         * same 60% the single 250 ms window asked for, now independent of when the boost
         * falls. The interactive job must be at the top in 90% of the samples. */
        sleep_ms(200);
        int hog_low = 0, inter_top = 0;
        char seen[SAMPLES + 1], seen_i[SAMPLES + 1];
        for (int k = 0; k < SAMPLES; k++) {
            int ph = prio_of(hog), pi = prio_of(inter);
            seen[k] = (char)('0' + ph);
            seen_i[k] = (char)('0' + pi);
            if (ph == 2) hog_low++;
            if (pi == 0) inter_top++;
            sleep_ms(25);
        }
        seen[SAMPLES] = seen_i[SAMPLES] = 0;
        tprintf("  priority samples every 25 ms: hog %s\n                                interactive %s\n", seen, seen_i);
        tprintf("  hog at the bottom in %d of %d samples, interactive at the top in %d\n", hog_low, SAMPLES,
                inter_top);
        CHECK(hog_low >= SAMPLES * 6 / 10);
        CHECK(inter_top >= SAMPLES * 9 / 10);
        int st;
        t_wait4(inter, &st, 0);
        long worst = ((volatile long *)sh->trace)[0], avg = ((volatile long *)sh->trace)[1];
        tprintf("  interactive wake-up lateness: average %ld us, worst %ld us\n", avg, worst);
        CHECK(avg < 3000);
        t_kill(hog, SIGKILL);
        t_wait4(hog, &st, 0);
        /* three equal CPU-bound jobs still all finish (round robin at the bottom level) */
        three_jobs();
        CHECK(transitions() >= 4);
    } else {
        tprintf("  unknown policy %s\n", policy);
        return 1;
    }
    return t_failures ? 1 : 0;
}
#endif
