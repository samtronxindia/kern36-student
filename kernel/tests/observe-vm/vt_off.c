/* vt_off - tracing off produces no virtual-memory events (kernel/tests/observe-vm).
 *
 * A child waits on a pipe, then maps 8 pages and touches them, forks, and exits. Three
 * sessions, each must record NO event of kinds 32-47:
 *   mask   SYSCALL only (the VM bits off), child attached;
 *   nomask K36TR_M_VM on, but the child is not traced (nobody attached);
 *   stop   K36TR_M_VM on and attached, then STOPPED before the child runs: nothing
 *          recorded after the stop (attaching itself records the child's regions,
 *          VM_REGION events, before the stop; those are not counted).
 * And one positive control: VM on, attached: VM events appear.
 * Prints "VTOFF <case> ok|FAIL ..." per case. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <k36_trace.h>

static int child_work(int rfd) {
    char c;
    if (read(rfd, &c, 1) != 1) _exit(1);
    char *p = mmap(NULL, 8 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) _exit(2);
    for (int i = 0; i < 8; i++) p[i * 4096] = 1;
    pid_t g = fork();
    if (g == 0) { p[0] = 2; _exit(0); }
    waitpid(g, NULL, 0);
    munmap(p, 8 * 4096);
    _exit(0);
}

/* VM events in the buffer, not counting the region snapshot taken when a process is
 * attached (VM_REGION with why ATTACH). */
static long count_vm(void) {
    static struct k36_trace_event ev[64];
    long vm = 0, n;
    while ((n = k36_trace_read(ev, 64, 0)) > 0)
        for (long i = 0; i < n; i++)
            if (ev[i].kind >= 32 && ev[i].kind <= 47 &&
                !(ev[i].kind == K36TR_EV_VM_REGION && ev[i].u.vm_region.why == K36TR_RGNWHY_ATTACH))
                vm++;
    return vm;
}

static int run(const char *name, unsigned mask, int attach, int stop_first, int expect_vm) {
    int fds[2];
    if (pipe(fds) < 0) return 1;
    pid_t pid = fork();
    if (pid == 0) { close(fds[1]); child_work(fds[0]); }
    close(fds[0]);
    struct k36_trace_config cfg = { K36TR_MODE_PROC, mask, K36TR_FOLLOW, attach ? pid : 0 };
    if (k36_trace_ctl(K36TR_START, &cfg, 0) < 0) { perror("k36_trace_ctl START"); return 1; }
    if (stop_first) k36_trace_ctl(K36TR_STOP, NULL, 0);
    struct k36_trace_status st0;
    memset(&st0, 0, sizeof st0);
    k36_trace_ctl(K36TR_STATUS, &st0, 0);
    if (write(fds[1], "go", 1) != 1) return 1;
    int status;
    waitpid(pid, &status, 0);
    usleep(50000);
    struct k36_trace_status st1;
    memset(&st1, 0, sizeof st1);
    k36_trace_ctl(K36TR_STATUS, &st1, 0);
    long vm = count_vm();
    if (!stop_first) k36_trace_ctl(K36TR_STOP, NULL, 0);
    vm += count_vm();
    int ok = expect_vm ? vm > 0 : vm == 0;
    if (stop_first && st1.recorded != st0.recorded) ok = 0;
    printf("VTOFF %s %s (vm events %ld, recorded %llu -> %llu)\n", name, ok ? "ok" : "FAIL", vm,
           (unsigned long long)st0.recorded, (unsigned long long)st1.recorded);
    close(fds[1]);
    return ok ? 0 : 1;
}

int main(void) {
    int bad = 0;
    bad += run("mask", K36TR_M_SYSCALL | K36TR_M_EXIT, 1, 0, 0);
    bad += run("nomask", K36TR_M_VM | K36TR_M_ALLOC, 0, 0, 0);
    bad += run("stop", K36TR_M_VM | K36TR_M_ALLOC, 1, 1, 0);
    bad += run("control", K36TR_M_VM | K36TR_M_ALLOC, 1, 0, 1);
    printf("VTOFF %s\n", bad ? "FAILED" : "PASSED");
    return bad != 0;
}
