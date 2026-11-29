#ifndef KFS_KERNEL /* user-space test: empty in the kernel build (see wrap.sh) */
/* fork / exit / wait4: trees, status encoding, WNOHANG, pid/pgid forms, orphans, zombies,
 * sessions and process groups. */
#include "tlib.h"

static int tree(int depth) {
    if (depth == 0) return 1;
    long a = t_fork();
    if (a == 0) t_exit(tree(depth - 1));
    long b = t_fork();
    if (b == 0) t_exit(tree(depth - 1));
    int sa = 0, sb = 0;
    if (t_wait4(a, &sa, 0) != a || t_wait4(b, &sb, 0) != b) return 200;
    return WEXITSTATUS(sa) + WEXITSTATUS(sb);
}

static struct k36_procinfo *find_info(long pid, struct k36_procinfo *pi) {
    for (int i = 0; sc2(SYS_k36_procinfo, i, pi) == 0; i++) if (pi->pid == pid) return pi;
    return 0;
}

int main(void) {
    long me = t_getpid();
    /* basic: child sees its parent, exit status 42 comes back */
    long pid = t_fork();
    if (pid == 0) t_exit(t_getppid() == me ? 42 : 1);
    CHECK(pid > me);
    int st = 0;
    CHECKEQ(t_wait4(pid, &st, 0), pid);
    CHECK(WIFEXITED(st));
    CHECKEQ(WEXITSTATUS(st), 42);
    CHECKEQ(st, 42 << 8);
    /* exit codes are truncated to 8 bits */
    pid = t_fork();
    if (pid == 0) t_exit(0x1234);
    t_wait4(pid, &st, 0);
    CHECKEQ(WEXITSTATUS(st), 0x34);

    /* a binary tree of depth 4: 16 leaves */
    pid = t_fork();
    if (pid == 0) t_exit(tree(4));
    t_wait4(pid, &st, 0);
    CHECKEQ(WEXITSTATUS(st), 16);

    /* no children */
    CHECKEQ(t_wait4(-1, &st, 0), -ECHILD);
    CHECKEQ(t_wait4(99999, &st, 0), -ECHILD);
    CHECKEQ(t_wait4(-1, &st, 0x1000), -EINVAL);

    /* WNOHANG while the child is alive, then a blocking wait */
    pid = t_fork();
    if (pid == 0) { sleep_ms(100); t_exit(7); }
    CHECKEQ(t_wait4(pid, &st, WNOHANG), 0);
    CHECKEQ(t_wait4(pid, &st, 0), pid);
    CHECKEQ(WEXITSTATUS(st), 7);

    /* zombie: visible as 'Z' until reaped; kill(pid, 0) works on it; ESRCH after reaping */
    pid = t_fork();
    if (pid == 0) t_exit(3);
    sleep_ms(50);
    struct k36_procinfo pi;
    CHECK(find_info(pid, &pi) && pi.state == 'Z' && pi.ppid == me);
    CHECKEQ(t_kill(pid, 0), 0);
    CHECKEQ(t_wait4(pid, (int *)1, 0), -EFAULT);    /* bad status pointer: not reaped */
    CHECKEQ(t_wait4(pid, &st, 0), pid);
    CHECKEQ(t_kill(pid, 0), -ESRCH);
    CHECK(!find_info(pid, &pi));

    /* wait4(-pgid) and wait4(0) */
    long c1 = t_fork();
    if (c1 == 0) { sleep_ms(30); t_exit(11); }
    CHECKEQ(sc2(SYS_setpgid, c1, c1), 0);
    CHECKEQ(sc1(SYS_getpgid, c1), c1);
    long c2 = t_fork();
    if (c2 == 0) t_exit(12);                         /* stays in our group */
    CHECKEQ(t_wait4(-c1, &st, 0), c1);
    CHECKEQ(WEXITSTATUS(st), 11);
    CHECKEQ(t_wait4(0, &st, 0), c2);
    CHECKEQ(WEXITSTATUS(st), 12);

    /* orphans are adopted by init (pid 1): result via a shared page */
    volatile long *shared = t_mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS);
    CHECK(shared != MAP_FAILED);
    shared[0] = 0;
    pid = t_fork();
    if (pid == 0) {
        if (t_fork() == 0) { sleep_ms(100); shared[0] = t_getppid(); t_exit(0); }
        t_exit(0);                                    /* parent dies first */
    }
    t_wait4(pid, &st, 0);
    for (int i = 0; i < 100 && !shared[0]; i++) sleep_ms(10);
    CHECKEQ(shared[0], 1);

    /* sessions and groups */
    pid = t_fork();
    if (pid == 0) {
        long p = t_getpid();
        if (sc0(SYS_setsid) != p) t_exit(1);
        if (sc1(SYS_getsid, 0) != p || sc0(SYS_getpgrp) != p) t_exit(2);
        if (sc0(SYS_setsid) != -EPERM) t_exit(3);    /* already a group leader */
        if (sc2(SYS_setpgid, 0, 0) != -EPERM) t_exit(4);  /* session leader */
        t_exit(0);
    }
    t_wait4(pid, &st, 0);
    CHECKEQ(st, 0);
    CHECKEQ(sc2(SYS_setpgid, 1, 1), -ESRCH);          /* init is not our child */
    CHECKEQ(sc2(SYS_setpgid, 0, -1), -EINVAL);
    CHECKEQ(sc1(SYS_getpgid, 99999), -ESRCH);

    /* vfork behaves like fork */
    pid = sc0(SYS_vfork);
    if (pid == 0) t_exit(5);
    t_wait4(pid, &st, 0);
    CHECKEQ(WEXITSTATUS(st), 5);

    /* many children at once, reaped in any order with wait4(-1) */
    long kids[40];
    for (int i = 0; i < 40; i++) { kids[i] = t_fork(); if (kids[i] == 0) { sleep_ms((i * 7) % 50); t_exit(i); } }
    int seen = 0, sum = 0;
    for (int i = 0; i < 40; i++) {
        long r = t_wait4(-1, &st, 0);
        if (r > 0) { seen++; sum += WEXITSTATUS(st); }
    }
    CHECKEQ(seen, 40);
    CHECKEQ(sum, 39 * 40 / 2);
    CHECKEQ(t_wait4(-1, &st, WNOHANG), -ECHILD);
    return t_failures ? 1 : 0;
}
#endif
