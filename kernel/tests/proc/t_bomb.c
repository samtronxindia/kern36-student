#ifndef KFS_KERNEL /* user-space test: empty in the kernel build (see wrap.sh) */
/* Fork bombs: the process limit stops them with -EAGAIN, the kernel survives, everything
 * can be killed and reaped, and fork works again afterwards. */
#include "tlib.h"

static long kids[400];

int main(void) {
    /* 1: one parent forks until refused */
    int n = 0;
    long err = 0;
    while (n < 400) {
        long pid = t_fork();
        if (pid == 0) { sc0(SYS_pause); t_exit(0); }
        if (pid < 0) { err = pid; break; }
        kids[n++] = pid;
    }
    tprintf("  forked %d children, then fork returned %ld\n", n, err);
    CHECK(n >= 200 && n < 256);
    CHECK(err == -EAGAIN || err == -ENOMEM);
    CHECK(t_fork() < 0);
    for (int i = 0; i < n; i++) t_kill(kids[i], SIGKILL);
    int reaped = 0, st;
    for (int i = 0; i < n; i++) {
        if (t_wait4(kids[i], &st, 0) == kids[i] && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL) reaped++;
    }
    CHECKEQ(reaped, n);

    /* 2: a real fork bomb in its own process group: everybody forks forever */
    volatile long *total = t_mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS);
    long leader = t_fork();
    if (leader == 0) {
        sc2(SYS_setpgid, 0, 0);
        for (;;) {
            long r = t_fork();
            if (r > 0) __atomic_fetch_add(total, 1, __ATOMIC_SEQ_CST);
            if (r < 0) sleep_ms(5);
        }
    }
    sc2(SYS_setpgid, leader, leader);
    sleep_ms(1500);
    tprintf("  fork bomb created %ld processes in 1.5 s\n", *total);
    CHECKEQ(t_kill(-leader, SIGKILL), 0);
    CHECKEQ(t_wait4(leader, &st, 0), leader);
    /* the others were reparented to init, which reaps them; wait until they are gone */
    long pid = -1;
    for (int i = 0; i < 200 && pid < 0; i++) {
        sleep_ms(25);
        pid = t_fork();
        if (pid == 0) t_exit(0);
    }
    CHECK(pid > 0);
    if (pid > 0) { t_wait4(pid, &st, 0); CHECKEQ(st, 0); }
    CHECK(*total > 50);
    return t_failures ? 1 : 0;
}
#endif
