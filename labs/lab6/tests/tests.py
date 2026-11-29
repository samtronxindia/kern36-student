# Lab 6 (locks and condition variables) tests. Run:  make grade LAB=6 O=build
# Each test runs `lab6test NAME` inside kern36: kernel threads call your code in
# kernel/labs/lab6_sync.c, and the kernel's report (lines starting with "lab6:") is copied
# into the failure message.
import os
from gradelib import *

LAB_TITLE = "Locks and condition variables"
SUBMIT = ["kernel/labs/lab6_sync.c"]

group("main", timeout=400, idle=60,
      hang_hint="the system stopped while your lab 6 code ran: a thread that never gives up the CPU or the lock")

_stress = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "user", "tests", "k36", "stress.sh")
if os.path.exists(_stress):
    guest_file("/grade/stress.sh", open(_stress).read(), 0o755)


def kernel_report(c):
    lines = [l for l in c.console.split("\n") if l.startswith("lab6:") or l.startswith("lab6test:") or "  hint:" in l]
    if len(lines) > 25:
        lines = lines[:25] + ["... (%d more lines)" % (len(lines) - 25)]
    return ("\n  report:\n" + "\n".join("    | " + l for l in lines)) if lines else ""


def headline(c):
    lines = [l for l in c.console.split("\n") if l.startswith("lab6:") or l.startswith("lab6test:") or "  hint:" in l]
    for l in lines:
        if "hint:" in l:
            return l.strip()
    for l in lines:
        if not l.endswith(": ok") and "ok\n" not in l and "counter (" not in l:
            return l.strip()
    return lines[0].strip() if lines else ""


def lab6(name, points, hint, stretch=False, timeout=120):
    @test("lab6test " + name, points=points, run="lab6test " + name, needs=["lab6test"], timeout=timeout,
          stretch=stretch)
    def _(c):
        if "LAB6TEST %s PASS" % name not in c.r.stdout:
            if stretch and "still the starter code" in c.console:
                raise NotAttempted("lab6_bb_read/lab6_bb_write are still the starter code")
            raise Fail("%s\n  `lab6test %s` %s:\n%s%s\n  hint: %s" % (headline(c) or "lab6test %s failed" % name, name, c.r.describe(), "\n".join(
                "    | " + l for l in c.r.stdout.strip().split("\n")), kernel_report(c), hint))


lab6("counter", 20, "part 1: lock and unlock lab6_counter_lock around the read, the preempt point and the write")
lab6("basic", 15, "part 2: one producer, one consumer (lab6_bb_read/lab6_bb_write)")
lab6("many", 25, "part 2: many producers and consumers, buffer of one record, bursts")
lab6("steal", 20, "part 2: after cv_wait returns, check the condition again (while, not if)")
lab6("close", 20, "part 2: end of file (writers == 0), broken pipe (readers == 0), a write bigger than the buffer")

# ---- stretch: the rest of the pipe contract, then real pipes through your buffer ----------
lab6("nonblock", 5, "stretch (a): in both wait loops, before waiting: if nonblock, return -EAGAIN (and unlock)",
     stretch=True)
lab6("eintr", 5, "stretch (b): wait with cv_wait_intr(); < 0 means a signal: return -EINTR, and unlock on the way out",
     stretch=True)
lab6("atomic", 5, "stretch (c): need = bb_room_needed(total, written): a write of up to 4096 bytes waits until it all fits",
     stretch=True)

PB = "lab6test --pipebuf "
PIPELINES = ["seq 1 20000 | sort -rn | head -n 1", "cat /bin/sh /bin/sh | wc -c; wc -c < /bin/sh",
             "seq 1 3000 | grep 7 | wc -l"]


@test("real pipes through your buffer: lab6pipe, shell pipelines, stress.sh", points=5, stretch=True,
      run=[PB + "lab6pipe"] + [PB + "sh -c '%s'" % p for p in PIPELINES] + [PB + "sh /grade/stress.sh"],
      needs=["lab6test", "lab6pipe"], timeout=60)
def _(c):
    if any(r.exit == 3 and "lab6test --pipebuf: not run" in r.stdout for r in c.rs):
        raise NotAttempted("real pipes use your buffer only once lab6test close, nonblock, eintr and atomic pass",
                           label="not run")
    lp = c.rs[0]
    if "LAB6PIPE summary: 0 failed" not in lp.stdout:
        bad = [l for l in lp.stdout.split("\n") if "FAIL" in l] or lp.stdout.split("\n")[-10:]
        raise Fail("lab6pipe with your buffer behind its pipes: %s\n%s" % (lp.describe(), "\n".join("    | " + l for l in bad)))
    c.rs[1].expect_stdout("20000\n", hint="a pipeline of three programs through your buffer")
    lines = c.rs[2].stdout.split()
    expect(len(lines) == 2 and int(lines[0]) == 2 * int(lines[1]),
           "`cat /bin/sh /bin/sh | wc -c` should count twice the size of /bin/sh; got %r" % c.rs[2].stdout)
    c.rs[3].expect_stdout("%d\n" % sum(1 for i in range(1, 3001) if "7" in str(i)))
    st = c.rs[4]
    st.expect_exit(0, hint="user/tests/k36/stress.sh: long pipelines, background jobs (all through your buffer)")
    expect("pipeline ok" in st.stdout, "stress.sh did not report 'pipeline ok':\n" + st.stdout[-800:])
