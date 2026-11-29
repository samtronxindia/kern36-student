# Lab 4 tests: FIFO (kernel/sched/policy_fifo.c), round robin (policy_rr.c), and the MLFQ
# stretch (policy_mlfq.c). Each policy gets its own boot (sched=fifo / rr / mlfq). The
# tests run `workload` (user/bin/workload.c), which reads the kernel's scheduling trace,
# and check the ORDER in which jobs ran and response/turnaround times with generous
# margins (QEMU's timing is not exact). Run with:  make grade LAB=4
import os
import sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from gradelib import *
from wl import wl

LAB_TITLE = "Scheduling"
SUBMIT = ["kernel/sched/policy_fifo.c", "kernel/sched/policy_rr.c", "kernel/sched/policy_mlfq.c"]

HANG = ("the system stopped running processes with your policy. Check that %s returns the head of the "
        "queue (pq_pop) and that every callback that receives a runnable job (enqueue, yielded, preempted) "
        "puts it on the queue (pq_push); a job that is lost never runs again")
group("fifo", cmdline="sched=fifo", idle=20, timeout=120, hang_hint=HANG % "fifo_pick_next()")
group("rr", cmdline="sched=rr", idle=20, timeout=120, hang_hint=HANG % "rr_pick_next()")
group("mlfq", cmdline="sched=mlfq", idle=20, timeout=150, hang_hint=HANG % "mlfq_pick_next()")


def near(x, want, tol):
    return abs(x - want) <= tol


# ---- FIFO (50) -------------------------------------------------------------------------
@test("FIFO: A, B, C arrive at 0 and run to completion in arrival order", points=20, group="fifo",
      run="workload A:100 B:100 C:100", timeout=20)
def _(c):
    w = wl(c)
    w.check(w.order() == ["A", "B", "C"], "expected A to run to completion, then B, then C (one run each), "
            "but the runs were %s" % w.order())
    for j, t in (("A", 100), ("B", 200), ("C", 300)):
        w.check(near(w.res[j]["turnaround"], t, 30), "turnaround of %s should be about %d ms" % (j, t))


@test("FIFO: convoy effect: a long job first makes the short ones wait", points=10, group="fifo",
      run="workload A:300 B:20 C:20", timeout=20)
def _(c):
    w = wl(c)
    w.check(w.order() == ["A", "B", "C"], "expected the runs A, B, C, got %s" % w.order())
    w.check(w.res["B"]["response"] >= 270, "B must wait until A has finished (no preemption in FIFO)")


@test("FIFO: a job that arrives later does not preempt the running one", points=10, group="fifo",
      run="workload A:200 B:50@50", timeout=20)
def _(c):
    w = wl(c)
    w.check(w.order() == ["A", "B"], "B arrives at 50 ms while A runs: FIFO lets A finish first "
            "(fifo_tick must never ask for preemption); runs were %s" % w.order())


@test("FIFO: a job that blocks goes to the back of the queue when it wakes", points=10, group="fifo",
      run="workload A:60,io=20/30 B:100", timeout=20)
def _(c):
    w = wl(c)
    b_runs = [r for r in w.runs() if r[0] == "B"]
    w.check(len(b_runs) == 1, "A runs 20 ms then sleeps; B then runs and must not be interrupted when A "
            "wakes up (A joins the tail of the queue). B ran in %d pieces" % len(b_runs))
    w.check(w.order()[:2] == ["A", "B"], "expected A first, then B; runs were %s" % w.order())


# ---- round robin (50) ------------------------------------------------------------------
def slices(w):
    """Lengths of all job runs except each job's last one (which may end early)."""
    runs = w.runs()
    last = {}
    for i, r in enumerate(runs):
        last[r[0]] = i
    return [r[2] for i, r in enumerate(runs) if last[r[0]] != i]


@test("RR: A, B, C alternate and finish at about the same time", points=20, group="rr",
      run="workload A:100 B:100 C:100", timeout=20)
def _(c):
    w = wl(c)
    o = w.order()
    w.check(o[:3] == ["A", "B", "C"], "the first runs should be A, B, C (arrival order); got %s" % o[:6])
    w.check(len(o) >= 20, "with 10 ms slices the three jobs should take turns about 30 times; there were only "
            "%d runs. Does rr_tick return 1 when the slice is over and another job is ready?" % len(o))
    for j, t in (("A", 0), ("B", 10), ("C", 20)):
        w.check(t - 4 <= w.res[j]["response"] <= t + 10, "response time of %s should be about %d ms: A runs a "
                "full 10 ms slice first, then B, then C (a job must get slice_left = RR_SLICE_MS whenever it is "
                "queued)" % (j, t))
    t = [w.res[j]["turnaround"] for j in "ABC"]
    w.check(max(t) - min(t) <= 40 and min(t) >= 240, "under RR all three finish near the end (about 280-300 ms)")


@test("RR: the time slice is 10 ms", points=10, group="rr", run="workload A:150 B:150", timeout=20)
def _(c):
    w = wl(c)
    s = slices(w)
    w.check(len(s) >= 8, "expected many runs of about 10 ms each, got runs of %s ms" % [r[2] for r in w.runs()][:20])
    med = sorted(s)[len(s) // 2]
    w.check(7 <= med <= 14, "the typical run lasted %d ms; it should be about RR_SLICE_MS = 10 ms. Is "
            "slice_left reset to RR_SLICE_MS whenever a job is (re)queued and at the end of a slice?" % med)


@test("RR: a job that arrives later gets the CPU within one round", points=10, group="rr",
      run="workload A:200 B:100@50", timeout=20)
def _(c):
    w = wl(c)
    w.check(w.res["B"]["response"] <= 25, "B arrived at 50 ms; with one other job and 10 ms slices it should "
            "run within about 10 ms, but its response time was %d ms" % w.res["B"]["response"])
    w.check(w.order().count("B") >= 5, "after B arrives, A and B should alternate")


@test("RR: an interactive job is woken promptly while a CPU hog runs", points=10, group="rr",
      run="workload H:300 I:40,io=2/10", timeout=20)
def _(c):
    w = wl(c)
    io = w.io.get("I", {})
    w.check(io.get("wakeups", 0) >= 10 and io.get("avg_late_us", 10 ** 9) <= 15000,
            "I sleeps 10 ms between 2 ms bursts; under RR it should wait at most one slice of H after waking, "
            "but on average it waited %.1f ms (%d wake-ups)" % (io.get("avg_late_us", 0) / 1000, io.get("wakeups", 0)))


# ---- MLFQ (stretch, bonus 20) ------------------------------------------------------------
@test("MLFQ: a CPU hog starts at priority 0 and is demoted to 2 (Rules 3, 4)", points=5, stretch=True,
      group="mlfq", run="workload -p H:300", timeout=20)
def _(c):
    w = wl(c)
    levels = [p["H"] for t, p in w.prio if "H" in p]
    w.check(levels and levels[0] == 0, "H should start at priority 0 (Rule 3); priority samples: %s" % levels[:30])
    w.check(2 in levels, "after using its allotments (50 ms at 0, 100 ms at 1) H should reach priority 2 "
            "(Rule 4); priority samples: %s" % levels[:40])


@test("MLFQ: a new job runs ahead of a demoted hog (Rules 1, 3)", points=5, stretch=True,
      group="mlfq", run="workload H:500 J:100@300", timeout=20)
def _(c):
    w = wl(c)
    w.check(w.res["J"]["response"] <= 5, "J arrives at top priority while H is at the bottom: it must run at "
            "once (Rule 1 preempts at the next tick); response was %d ms" % w.res["J"]["response"])
    w.check(w.res["J"]["turnaround"] <= 175, "J should run almost alone until it is done (about 100 ms; a "
            "priority boost may interrupt it briefly), but its turnaround was %d ms" % w.res["J"]["turnaround"])


@test("MLFQ: an interactive job stays on top and is woken promptly despite 3 hogs", points=5, stretch=True,
      group="mlfq", run="workload -p H1:400 H2:400 H3:400 I:50,io=2/10", timeout=30)
def _(c):
    w = wl(c)
    levels = [p["I"] for t, p in w.prio if "I" in p]
    top = sum(1 for l in levels if l == 0)
    w.check(levels and top >= 0.7 * len(levels), "I uses little CPU, so it should stay at priority 0 most "
            "of the time; it was at 0 in %d of %d samples" % (top, len(levels)))
    io = w.io.get("I", {})
    w.check(io.get("avg_late_us", 10 ** 9) <= 6000, "I should run within a tick or two of waking (Rule 1), "
            "but it waited %.1f ms on average" % (io.get("avg_late_us", 0) / 1000))


@test("MLFQ: the priority boost lifts a hog back to the top every second (Rule 5)", points=5, stretch=True,
      group="mlfq", run="workload -p H:2300", timeout=30)
def _(c):
    w = wl(c)
    levels = [p["H"] for t, p in w.prio if "H" in p]
    i2 = levels.index(2) if 2 in levels else None
    w.check(i2 is not None and any(l < 2 for l in levels[i2:]), "after H has sunk to priority 2, the boost "
            "(every MLFQ_BOOST_MS = 1000 ms) must move it back to 0; samples: %s" % levels[::5])
