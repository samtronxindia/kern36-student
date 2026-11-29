# Lab 3 tests: the k36_getprocname system call (kernel/include/kernel/syscall_list.h and
# kernel/syscall/sys_lab3.c); stretch: k36_syscount. Run with:  make grade LAB=3
import re
from gradelib import *

LAB_TITLE = "A system call"
SUBMIT = ["kernel/include/kernel/syscall_list.h", "kernel/syscall/sys_lab3.c"]

program("labs/lab3/tests/t_getprocname.c")
program("labs/lab3/tests/t_getprocname.c", name="t_getprocname_with_31_chars_xxx")   # 31 characters
program("labs/lab3/tests/t_syscount.c")

group("badptr", idle=15, timeout=90,
      hang_hint="the kernel stopped responding during a bad-pointer test")

# Hints follow what actually happened: ENOSYS means the call is not there yet (nothing about
# pointers applies); a crash or a killed test program is what writing to a user pointer
# directly looks like; a wrong error code is about copy_to_user's result.
ENOSYS_HINT = ("the call returned -1 with errno ENOSYS: the kernel does not know system call 1201 yet.\n"
               "  hint: did you add the SYSCALL(1201, k36_getprocname, L) line to syscall_list.h, and does "
               "sys_k36_getprocname return something other than -ENOSYS?")
DEREF_HINT = ("never write to a user pointer directly (memcpy, strcpy, buf[i] = ...) in the kernel: a bad "
              "pointer then crashes the whole kernel. Use copy_to_user(), which checks the address and "
              "returns -EFAULT")
EFAULT_HINT = ("copy_to_user() returns a negative value when buf is not writable user memory: then return "
               "-EFAULT (and check the length, -ERANGE, before copying)")


def lines(c):
    c.r.expect_exit(0)
    out = {}
    for l in c.r.stdout.split("\n"):
        if l.strip():
            k, _, rest = l.partition(" ")
            out[k] = rest
    if any("errno=ENOSYS" in v for v in out.values()):
        raise Fail(ENOSYS_HINT)
    return out


def field(s, name):
    m = re.search(r'%s=("[^"]*"|\S+)' % name, s or "")
    return m.group(1).strip('"') if m else None


@test("worked example: k36_uptime_ms works", points=0, run="uptime_ms", needs=["uptime_ms"])
def _(c):
    c.r.expect_exit(0)
    c.r.expect_in_stdout("kern36 has been up for")


@test("pid 0 = the calling process: name and length", points=20, run="t_getprocname good")
def _(c):
    o = lines(c)
    expect(field(o.get("self"), "ret") == "13" and field(o.get("self"), "buf") == "t_getprocname",
           "k36_getprocname(0, buf, 32) in a program called t_getprocname should return 13 and fill buf "
           "with \"t_getprocname\"; got: %s" % o.get("self"))
    expect(field(o.get("ownpid"), "ret") == "13" and field(o.get("ownpid"), "buf") == "t_getprocname",
           "k36_getprocname(getpid(), buf, 32) should give the same as pid 0; got: %s" % o.get("ownpid"))


@test("other processes: the parent, and every process ps can see", points=20, run="t_getprocname good")
def _(c):
    o = lines(c)
    want = field(o.get("parent-ps"), "name")
    expect(field(o.get("parent"), "buf") == want, "the parent's name should be %r (as ps shows it); got: %s"
           % (want, o.get("parent")))
    expect(field(o.get("all"), "bad") == "0", "k36_getprocname disagrees with ps for some process: %s"
           % (o.get("all-mismatch") or o.get("all")))


@test("a buffer of exactly strlen(name) + 1 bytes is enough", points=5, run="t_getprocname good")
def _(c):
    o = lines(c)
    expect(field(o.get("exact"), "ret") == "13", "len = 14 (13 characters + NUL) must work; got: %s" % o.get("exact"))


@test("a 31-character name (the longest) is copied completely", points=5, run="t_getprocname_with_31_chars_xxx good")
def _(c):
    o = lines(c)
    expect(field(o.get("self"), "ret") == "31" and field(o.get("self"), "buf") == "t_getprocname_with_31_chars_xxx",
           "expected ret=31 and the whole name; got: %s" % o.get("self"))


@test("no such process: -1 with errno ESRCH", points=10, run="t_getprocname errors")
def _(c):
    o = lines(c)
    for k in ("nopid", "negpid"):
        expect(field(o.get(k), "ret") == "-1" and field(o.get(k), "errno") == "ESRCH",
               "%s: expected ret=-1 errno=ESRCH, got: %s (return -ESRCH when proc_by_pid() finds nothing, "
               "and for a negative pid)" % (k, o.get(k)))


@test("buffer too small: -1 with errno ERANGE, and the buffer is not touched", points=10, run="t_getprocname errors")
def _(c):
    o = lines(c)
    for k in ("short", "zero", "neglen"):
        expect(field(o.get(k), "ret") == "-1" and field(o.get(k), "errno") == "ERANGE",
               "%s: expected ret=-1 errno=ERANGE, got: %s (len must be at least strlen(name) + 1; check it "
               "BEFORE copying anything, and treat a negative len as too small)" % (k, o.get(k)))
    expect(o.get("short-untouched") == "1", "the buffer was modified although the call failed with ERANGE")


def badptr(mode, points, what):
    @test("bad pointer (%s): -1 with errno EFAULT, kernel survives" % what, points=points, group="badptr",
          run="t_getprocname " + mode, hint=DEREF_HINT)
    def _(c):
        o = lines(c)       # ENOSYS, or the test program killed: reported there (with DEREF_HINT if killed)
        expect("alive" in o, "the test program did not survive the call\n  hint: " + DEREF_HINT)
        expect(field(o.get(mode), "ret") == "-1" and field(o.get(mode), "errno") == "EFAULT",
               "k36_getprocname(0, %s, 32): expected ret=-1 errno=EFAULT, got: %s\n  hint: %s"
               % (what, o.get(mode), EFAULT_HINT))


badptr("readonly", 8, "a read-only string literal")
badptr("unmapped", 7, "an unmapped address")
badptr("kernel", 8, "a kernel address")
badptr("null", 7, "NULL")


# ---- stretch: k36_syscount ---------------------------------------------------------------
@test("k36_syscount counts every system call of the caller", points=10, stretch=True, run="t_syscount")
def _(c):
    c.r.expect_exit(0)
    m = re.search(r"first=(-?\d+) after10=(-?\d+) child=(-?\d+) parent=(-?\d+)", c.r.stdout)
    expect(m is not None, "t_syscount printed: %r" % c.r.stdout)
    c0, c1, cc, cp = map(int, m.groups())
    expect(c0 > 0, "k36_syscount() returned %d: is SYSCALL(1202, k36_syscount, L) in syscall_list.h and does "
           "lab3_count_syscall() count?" % c0)
    expect(c1 - c0 == 11, "10 getpid() calls and one more k36_syscount() should add 11; the count went from %d "
           "to %d" % (c0, c1))


@test("k36_syscount: a new process starts counting from zero", points=10, stretch=True, run="t_syscount")
def _(c):
    m = re.search(r"first=(-?\d+) after10=(-?\d+) child=(-?\d+) parent=(-?\d+)", c.r.stdout)
    expect(m is not None, "t_syscount printed: %r" % c.r.stdout)
    c0, c1, cc, cp = map(int, m.groups())
    expect(cc == 1, "a child's first system call after fork() should see a count of 1 (its own k36_syscount); "
           "got %d. Counters are per process: reset when the slot's pid changes" % cc)
    expect(cp > c1, "the parent's count should keep growing (%d then %d)" % (c1, cp))
