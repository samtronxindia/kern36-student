/* Unit test of user/lib/tracefmt_sched.c on the build host: build events by hand and
 * compare the sentences, word for word, with what docs/observe-sched.md promises. */
#include <stdio.h>
#include <string.h>
#include "../../../../user/lib/tracefmt_sched.h"

static int failures, checks;

static void expect(const char *what, const struct k36_trace_event *e, int verbose, const char *want) {
    char buf[600];
    int n = tracefmt_sched(e, buf, sizeof buf, verbose);
    checks++;
    if (n != (int)strlen(buf) || strcmp(buf, want)) {
        printf("FAIL %s\n  got:  %s\n  want: %s\n", what, buf, want);
        failures++;
    }
}

static int starter_pid(void) { return 23; }
static const char *names(int pid) {
    switch (pid) {
    case 23: return "spin";
    case 24: return "spin";
    case 18: return "sh";
    }
    return NULL;
}

static struct k36_trace_event ev(int kind, int pid, const char *comm) {
    struct k36_trace_event e;
    memset(&e, 0, sizeof e);
    e.kind = (uint16_t)kind;
    e.pid = pid;
    snprintf(e.comm, sizeof e.comm, "%s", comm);
    return e;
}

int main(void) {
    tracefmt_sched_set_namer(names);
    struct k36_trace_event e;

    e = ev(K36TR_EV_SCHED_RUN, 23, "spin");
    memcpy(e.u.run.policy, "rr", 3);
    e.u.run.nready = 2; e.u.run.nlisted = 2; e.u.run.ready[0] = 24; e.u.run.ready[1] = 18;
    expect("run with two ready", &e, 0,
           "pid 23 (spin) is now running on the CPU; 2 others are ready: 24 (spin), 18 (sh)");
    e.u.run.nready = 0; e.u.run.nlisted = 0; e.u.run.flags = K36TR_RUNF_FIRST;
    expect("run, first time, nobody ready", &e, 0,
           "pid 23 (spin) is now running on the CPU for the first time; no other process is ready");
    memcpy(e.u.run.policy, "mlfq", 5);
    e.u.run.flags = 0; e.u.run.level = 1; e.u.run.nready = 13; e.u.run.nlisted = 1;
    e.u.run.ready[0] = 18; e.u.run.ready_level[0] = 0;
    expect("run under mlfq, more ready than listed", &e, 0,
           "pid 23 (spin, level 1) is now running on the CPU; 13 others are ready: 18 (sh, level 0), ...");
    e = ev(K36TR_EV_SCHED_RUN, 0, "idle");
    expect("idle", &e, 0, "nothing is ready: the CPU runs the idle task (it halts until the next interrupt)");

    e = ev(K36TR_EV_SCHED_STOP, 23, "spin");
    e.u.stop.why = K36TR_STOP_PREEMPT; e.u.stop.ran_ns = 10000000;
    expect("preempted at the end of the slice", &e, 0,
           "pid 23 (spin) used up its time slice (ran 10 ms) and goes to the back of the ready queue");
    e.u.stop.flags = K36TR_STOPF_HIGHER; e.u.stop.ran_ns = 4000000;
    expect("preempted by a higher priority", &e, 0,
           "pid 23 (spin) is preempted after 4 ms: a process with a higher priority is ready; it goes back to the ready queue");
    e = ev(K36TR_EV_SCHED_STOP, 18, "sh");
    e.u.stop.why = K36TR_STOP_BLOCK; e.u.stop.waited = K36TR_WAIT_CHILD; e.u.stop.wait_arg = 23;
    expect("blocked on a child", &e, 0, "pid 18 (sh) is blocked: waiting for its child 23 to exit");
    e.u.stop.waited = K36TR_WAIT_TTY; e.u.stop.wait_arg = 0;
    expect("blocked on the keyboard", &e, 0, "pid 18 (sh) is blocked: waiting for keyboard input (read on fd 0)");
    e.u.stop.waited = K36TR_WAIT_SLEEP; e.u.stop.wait_arg = 100;
    expect("sleeping", &e, 0, "pid 18 (sh) is blocked: sleeping for 100 ms");
    e.u.stop.waited = K36TR_WAIT_OTHER; e.u.stop.syscall_nr = 7; memcpy(e.u.stop.object, "", 1);
    expect("blocked in a system call", &e, 0, "pid 18 (sh) is blocked: waiting in the system call poll()");
    e.u.stop.why = K36TR_STOP_EXIT; e.u.stop.status = 2 << 8;
    expect("exit", &e, 0, "pid 18 (sh) leaves the CPU for good (exited with 2)");

    e = ev(K36TR_EV_SCHED_READY, 18, "sh");
    e.u.ready.why = K36TR_READY_WOKEN; e.u.ready.waited = K36TR_WAIT_CHILD; e.u.ready.waker_pid = 23;
    memcpy(e.u.ready.waker_comm, "spin", 5);
    expect("woken by a child", &e, 0,
           "pid 18 (sh) wakes up: a child exited (woken by pid 23 (spin)); it goes to the ready queue");
    e.u.ready.waker_pid = 0; e.u.ready.waker_irq = 0x31; e.u.ready.waited = K36TR_WAIT_TTY;
    expect("woken by the keyboard", &e, 0,
           "pid 18 (sh) wakes up: keyboard input arrived (the keyboard interrupt woke it); it goes to the ready queue");
    e = ev(K36TR_EV_SCHED_READY, 24, "spin");
    e.u.ready.why = K36TR_READY_NEW; e.u.ready.nready = 3;
    expect("new", &e, 0, "pid 24 (spin) is new and joins the ready queue");
    expect("new, verbose", &e, 1, "pid 24 (spin) is new and joins the ready queue; 3 processes are ready");

    e = ev(K36TR_EV_SCHED_PRIO, 23, "spin");
    e.u.prio.old_level = 0; e.u.prio.new_level = 1; e.u.prio.why = K36TR_PRIO_DEMOTE;
    expect("demoted", &e, 0,
           "pid 23 (spin) used up its time allotment at level 0 and moves down to level 1 (lower priority)");
    e.u.prio.old_level = 2; e.u.prio.new_level = 0; e.u.prio.why = K36TR_PRIO_BOOST;
    expect("boost", &e, 0, "pid 23 (spin) gets a priority boost: back up to level 0 (was 2)");

    e = ev(K36TR_EV_PROC_FORK, 18, "sh");
    e.u.fork.child_pid = 23; e.u.fork.nchildren = 1;
    expect("fork", &e, 0, "pid 18 (sh) calls fork: new child pid 23, a copy of itself");
    e = ev(K36TR_EV_PROC_EXEC, 23, "spin");
    memcpy(e.u.exec.old_comm, "sh", 3);
    memcpy(e.u.exec.path, "/bin/spin", 10);
    expect("exec", &e, 0, "pid 23 (sh) calls exec: it now runs /bin/spin (same pid, new program)");
    tracefmt_sched_set_starter(starter_pid);        /* pid 23 is the command the viewer started */
    expect("exec of the command the viewer started", &e, 0,
           "the viewer starts /bin/spin as pid 23 (it forked, then called exec)");
    expect("a second exec of that pid is an ordinary exec", &e, 0,
           "pid 23 (sh) calls exec: it now runs /bin/spin (same pid, new program)");
    tracefmt_sched_set_starter(NULL);
    e = ev(K36TR_EV_PROC_EXIT, 23, "spin");
    e.u.pexit.status = 0; e.u.pexit.ppid = 18; memcpy(e.u.pexit.parent_comm, "sh", 3);
    expect("exit, zombie", &e, 0,
           "pid 23 (spin) exited with 0; it is a zombie until its parent pid 18 (sh) collects it with wait");
    e.u.pexit.autoreap = 1; e.u.pexit.norphans = 2;
    expect("exit, no zombie, orphans", &e, 0,
           "pid 23 (spin) exited with 0; its parent ignores SIGCHLD, so it is removed at once (no zombie); "
           "its 2 children become orphans");
    e = ev(K36TR_EV_PROC_REAP, 18, "sh");
    e.u.reap.child_pid = 23; e.u.reap.status = 9; e.u.reap.zombie_ns = 3000000;
    memcpy(e.u.reap.child_comm, "spin", 5);
    expect("wait", &e, 0,
           "pid 18 (sh) collects its child pid 23 (spin) with wait (it was killed by SIGKILL); it was a zombie for 3 ms");
    e = ev(K36TR_EV_PROC_ORPHAN, 24, "spin");
    e.u.orphan.old_ppid = 23; e.u.orphan.new_ppid = 1; memcpy(e.u.orphan.old_parent_comm, "spin", 5);
    expect("orphan", &e, 0, "pid 24 (spin) is an orphan: its parent pid 23 (spin) exited; init (pid 1) adopts it");
    e = ev(K36TR_EV_PROC_SIGNAL, 23, "spin");
    e.u.sig.sig = 2; e.u.sig.sender_pid = 0;
    expect("Ctrl+C", &e, 0,
           "the kernel sends SIGINT to pid 23 (spin) (from the terminal: Ctrl+C); pending until it next returns to user mode");
    e.u.sig.sig = 11; e.u.sig.fault = 1;
    expect("fault", &e, 0,
           "pid 23 (spin) caused a CPU fault: the kernel sends it SIGSEGV; pending until it next returns to user mode");
    e = ev(K36TR_EV_PROC_SIGACT, 23, "spin");
    e.u.sigact.sig = 15; e.u.sigact.action = K36TR_SIGA_KILL;
    expect("default action", &e, 0, "pid 23 (spin) gets SIGTERM: the default action terminates it");

    e = ev(K36TR_EV_SYSCALL_ENTER, 23, "spin");
    char buf[64] = "x";
    checks++;
    if (tracefmt_sched(&e, buf, sizeof buf, 0) != 0) { printf("FAIL kind 1 is not ours\n"); failures++; }
    e = ev(K36TR_EV_SCHED_RUN, 23, "spin");
    checks++;
    if (tracefmt_sched(&e, buf, 8, 0) != 7 || strlen(buf) != 7) { printf("FAIL truncation\n"); failures++; }

    printf("%s: %d checks, %d failures\n", failures ? "FAIL" : "OK", checks, failures);
    return failures != 0;
}
