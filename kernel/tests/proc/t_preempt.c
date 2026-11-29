#ifndef KFS_KERNEL /* user-space test: empty in the kernel build (see wrap.sh) */
/* Preemption: two CPU-bound processes that never block or yield both make progress, and
 * a sleeping process still gets the CPU back on time while they spin. */
#include "tlib.h"

static int find_cpu(long pid, long *cpu_ms) {
    struct k36_procinfo pi;
    for (int i = 0; sc2(SYS_k36_procinfo, i, &pi) == 0; i++)
        if (pi.pid == pid) { *cpu_ms = (long)pi.cpu_ms; return 1; }
    return 0;
}

int main(void) {
    volatile unsigned long *cnt = t_mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS);
    CHECK(cnt != MAP_FAILED);
    long kids[2];
    for (int i = 0; i < 2; i++) {
        kids[i] = t_fork();
        if (kids[i] == 0) for (;;) cnt[i]++;       /* pure spinning, no system calls */
    }
    long late_max = 0;
    unsigned long prev0 = 0, prev1 = 0;
    int rounds_both = 0;
    for (int r = 0; r < 10; r++) {
        long t0 = now_us();
        sleep_ms(50);
        long late = now_us() - t0 - 50000;
        if (late > late_max) late_max = late;
        unsigned long c0 = cnt[0], c1 = cnt[1];
        if (c0 > prev0 && c1 > prev1) rounds_both++;
        prev0 = c0; prev1 = c1;
    }
    long cpu0 = 0, cpu1 = 0;
    find_cpu(kids[0], &cpu0);
    find_cpu(kids[1], &cpu1);
    tprintf("  counters %lu / %lu, cpu %ld / %ld ms, both advanced in %d/10 rounds, worst wake-up lateness %ld us\n",
            prev0, prev1, cpu0, cpu1, rounds_both, late_max);
    CHECK(rounds_both >= 9);
    CHECK(cpu0 > 0 && cpu1 > 0);
    CHECK(cpu0 < 3 * cpu1 + 20 && cpu1 < 3 * cpu0 + 20);   /* roughly fair */
    CHECK(late_max < 30000);                                /* the sleeper was not starved */
    for (int i = 0; i < 2; i++) {
        CHECKEQ(t_kill(kids[i], SIGKILL), 0);
        int st = 0;
        CHECKEQ(t_wait4(kids[i], &st, 0), kids[i]);
        CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL);
    }
    return t_failures ? 1 : 0;
}
#endif
