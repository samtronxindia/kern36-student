# Lab 2 tests: `pipe cmd1 cmd2` (user/labs/pipe.c); stretch: pipes in tsh (user/labs/tsh.c).
# Run with:  make grade LAB=2
from gradelib import *

LAB_TITLE = "Processes and pipes"
SUBMIT = ["user/labs/pipe.c", "user/labs/tsh.c"]

for p in ("bigout", "countin", "lateout", "exit7", "fdcheck", "readone"):
    program("labs/lab2/tests/%s.c" % p)

BIG = "lines=20000 bytes=240000 sum=%d\n" % (sum(sum(("line %06d\n" % i).encode()) for i in range(20000)) % (1 << 32))

# Doing the work yourself: every `pipe ...` and `tsh` command below is watched by the kernel
# (calls=True, kernel/proc/watch.c): it reports how many pipe()/fork() calls each process made
# and which programs it exec'd. `pipe` must call pipe() once and fork() twice itself, and
# neither it nor its children may run a shell (`sh -c "cmd1 | cmd2"` does the lab's work
# for you); the same holds for the pipelines of tsh.
SHELLS = ("sh", "tsh", "bash", "dash", "ash")


def own_work(r, prog="pipe", pipes=1, forks=2, at_least=False):
    """Fail unless the `prog` process called pipe() `pipes` times (at least that often if
    at_least) and fork() `forks` times (unless None) itself, and nothing it started (nor
    itself) exec'd a shell."""
    if r.calls is None:
        raise Fail("`%s`: the kernel did not report what the command did (%s): grader problem, please report it"
                   % (r.cmd, r.calls_error or "no records"))
    image, family = r.watched(prog)
    if image is None:
        raise Fail("`%s`: %s was never started (expected an exec of %s)" % (r.cmd, prog, prog))
    wrong = []
    shells = [x for x in [image] + family if x["end"] == "exec" and x["next"] in SHELLS]
    if shells:
        wrong.append("it ran a shell (%s exec'd /bin/%s)" % (
            "the %s process itself" % prog if shells[0]["pid"] == image["pid"] else "a process it started",
            shells[0]["next"]))
    if image["pipe"] < pipes or (image["pipe"] > pipes and not at_least):
        wrong.append("it called pipe() %d time(s), expected %s%d" % (image["pipe"], "at least " if at_least else "", pipes))
    if forks is not None and image["fork"] != forks:
        wrong.append("it called fork() %d time(s), expected %d" % (image["fork"], forks))
    if wrong:
        raise Fail("`%s` did not do the work itself: %s. The point of lab 2 is to call pipe(), fork(), dup2() "
                   "and exec yourself; handing the command line to a shell (system(), popen(), "
                   "execl(\"/bin/sh\", ...)) gets no points." % (r.cmd, "; ".join(wrong)))


HANG = ("pipe did not finish. Usual causes: the parent waits for cmd1 before it has started cmd2 "
        "(cmd1 fills the pipe and blocks forever), or some process still holds the pipe's WRITE end, "
        "so cmd2 never sees end-of-file: the parent and BOTH children must close both pipe ends "
        "(after dup2 in the children)")


@test("pipe ls wc: same output as the shell's  ls | wc", points=15,
      run=["cd /bin && pipe ls wc", "cd /bin && ls | wc"], needs=["pipe"], hint=HANG, calls=True)
def _(c):
    mine, shell = c.rs
    mine.expect_exit(0)
    mine.expect_stdout(shell.stdout, hint="cmd1's stdout must go into the pipe (dup2(fd[1], 1)) and cmd2's stdin come from it (dup2(fd[0], 0))")
    own_work(mine)


@test("240000 bytes through the pipe (more than it holds): all data arrives, no deadlock", points=20,
      run="pipe bigout countin", needs=["pipe"], hint=HANG, calls=True)
def _(c):
    c.r.expect_exit(0)
    c.r.expect_stdout(BIG, hint="countin must read exactly what bigout wrote")
    own_work(c.r)


@test("the reader stops reading early: the writer must not hang", points=15,
      run="pipe bigout readone", needs=["pipe"], calls=True,
      hint="bigout blocks on a full pipe forever if anyone still holds the READ end after `readone` "
           "exits: the parent and cmd1 must close fd[0] (then bigout gets SIGPIPE and stops)")
def _(c):
    c.r.expect_stdout("line 000000\n", hint="readone prints the first line it reads from the pipe")
    c.r.expect_exit(5, hint="pipe exits with cmd2's status (readone exits with 5)")
    own_work(c.r)


@test("pipe waits for BOTH children before it exits", points=10,
      run="pipe lateout cat", needs=["pipe"], hint=HANG, calls=True)
def _(c):
    c.r.expect_exit(0)
    c.r.expect_stdout("late output\n", hint="lateout prints after 300 ms; if pipe exits before its children, "
                      "their output is lost: waitpid() for both children")
    expect(c.r.ms >= 280, "pipe returned after %d ms, but lateout needs 300 ms: wait for both children" % c.r.ms)
    own_work(c.r)


@test("exit status is cmd2's exit status", points=10,
      run=["pipe true exit7", "pipe exit7 true", "pipe true false"], needs=["pipe"], hint=HANG, calls=True)
def _(c):
    c.rs[0].expect_exit(7, hint="return WEXITSTATUS of cmd2's status (shell_status(status2))")
    c.rs[1].expect_exit(0, hint="the status of cmd1 does not matter, only cmd2's")
    c.rs[2].expect_exit(1)
    for r in c.rs:
        own_work(r)


@test("unknown command: error message, exit 127 from that child, no extra processes", points=15,
      run=["pipe nosuchcmd countin", "pipe ls nosuchcmd2"], needs=["pipe"], hint=HANG, calls=True)
def _(c):
    a, b = c.rs
    a.expect_stderr_match(r"^pipe: nosuchcmd: No such file or directory$",
                          hint='after a failed execlp: fprintf(stderr, "pipe: %s: %s\\n", cmd, strerror(errno)); _exit(127)')
    expect(a.stderr.count("nosuchcmd") == 1, "the error message appears %d times; a child whose exec failed must "
           "_exit() right away (otherwise it goes on running the parent's code)" % a.stderr.count("nosuchcmd"))
    a.expect_stdout("lines=0 bytes=0 sum=0\n", hint="cmd2 should still run and see end-of-file")
    a.expect_exit(0, hint="the exit status is cmd2's (countin succeeded)")
    b.expect_stderr_match(r"^pipe: nosuchcmd2: No such file or directory$")
    b.expect_exit(127, hint="cmd2 could not be run: its child exits with 127, and pipe returns cmd2's status")
    own_work(a)
    own_work(b)


@test("the commands see only descriptors 0, 1 and 2 (all pipe ends closed)", points=10,
      run=["pipe fdcheck cat", "pipe true fdcheck"], needs=["pipe"], hint=HANG, calls=True)
def _(c):
    for r, who in zip(c.rs, ("cmd1", "cmd2")):
        r.expect_exit(0)
        got = [l for l in r.stderr.split("\n") if l.startswith("open:")]
        expect(got == ["open: 0 1 2"], "in %s (`%s`) the open descriptors were %r; expected exactly 'open: 0 1 2'. "
               "After dup2() the child must close BOTH pipe descriptors" % (who, r.cmd, got[0] if got else r.stderr))
    for r in c.rs:
        own_work(r)


@test("usage message for a wrong number of arguments", points=5,
      run=["pipe", "pipe ls", "pipe ls wc cat"], needs=["pipe"])
def _(c):
    for r in c.rs:
        r.expect_exit(1)
        r.expect_stderr_match(r"^usage: pipe cmd1 cmd2$")
        r.expect_empty_stdout()


# ---- stretch: pipes in tsh -------------------------------------------------------------
@test("tsh: single commands still work (cd, exit status)", points=0, stretch=True,
      run="tsh", stdin="cd /etc\ncat hostname\nfalse\nexit\n", needs=["tsh"], calls=True)
def _(c):
    c.r.expect_exit(1, hint="`exit` without a number returns the last status (false -> 1)")
    expect(c.r.stdout.strip() != "", "cat hostname printed nothing")
    own_work(c.r, "tsh", pipes=0, forks=None, at_least=True)


@test("tsh: two-stage pipeline  echo hello world | tr a-z A-Z", points=10, stretch=True,
      run="tsh", stdin="echo hello world | tr a-z A-Z\nbigout | countin\nexit\n", needs=["tsh"], hint=HANG,
      calls=True)
def _(c):
    c.r.expect_stdout("HELLO WORLD\n" + BIG, hint="run_pipeline() in user/labs/tsh.c")
    own_work(c.r, "tsh", pipes=2, forks=None, at_least=True)


@test("tsh: N-stage pipelines (3 and 5 commands)", points=10, stretch=True,
      run="tsh", stdin="bigout | cat | countin\nls / | sort | head -n 2 | wc -l\n"
                       "true | false\nexit\n", needs=["tsh"], hint=HANG, calls=True)
def _(c):
    c.r.expect_stdout(BIG + "2\n", hint="every command but the last writes into a new pipe; command i reads the pipe of command i-1")
    c.r.expect_exit(1, hint="the status of a pipeline is the status of its last command")
    own_work(c.r, "tsh", pipes=6, forks=None, at_least=True)
