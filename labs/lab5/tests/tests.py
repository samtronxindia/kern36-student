# Lab 5 (paging) tests. Run:  make grade LAB=5 O=build
# Each test runs `lab5test NAME` inside kern36. The test itself runs in the kernel and
# compares your functions in kernel/labs/lab5_paging.c with the reference walk; its
# detailed report (lines starting with "lab5:") is copied into the failure message.
from gradelib import *

LAB_TITLE = "Paging"
SUBMIT = ["kernel/labs/lab5_paging.c"]

HANG = ("the kernel stopped while running your code: look for a loop in lab5_walk/lab5_map "
        "that never ends (the level must go 4, 3, 2, 1)")
group("main", hang_hint=HANG)
group("pagefault", cmdline="pagefault=lab", timeout=180,
      hang_hint="with pagefault=lab every page fault calls your lab5_page_fault(); see the handout, stretch part")


def kernel_report(c, prefix="lab5:"):
    lines = [l for l in c.console.split("\n") if l.startswith(prefix)]
    if not lines:
        return ""
    if len(lines) > 30:
        lines = lines[:30] + ["... (%d more lines)" % (len(lines) - 30)]
    return "\n  kernel report:\n" + "\n".join("    | " + l for l in lines)


def headline(c, prefix="lab5:"):
    """The most telling kernel line: the hint or the recorded mistake, else the first one."""
    lines = [l[len(prefix):].strip() for l in c.console.split("\n") if l.startswith(prefix)]
    for key in ("your walk made a mistake:", "hint:", "made a mistake:"):
        for l in lines:
            if key in l:
                return l
    return lines[0] if lines else ""


def lab5(name, points, hint, stretch=False):
    @test("lab5test " + name, points=points, run="lab5test " + name, needs=["lab5test"],
          stretch=stretch, timeout=60)
    def _(c):
        if c.r.exit == 2 or "ERROR" in c.r.stdout:
            raise Fail("lab5test could not run the test:\n" + c.r.stdout + c.r.stderr)
        if "LAB5TEST %s PASS" % name not in c.r.stdout:
            raise Fail("%s\n  %s%s\n  hint: %s" % (headline(c) or "lab5test %s failed" % name,
                                                  c.r.stdout.strip() or c.r.describe(), kernel_report(c), hint))


lab5("index", 10, "lab5_index(): index = (va >> (12 + 9 * (level - 1))) & 0x1FF")
lab5("canonical", 5, "lab5_is_canonical(): bits 63..47 all 0 or all 1")
lab5("walk-user", 25, "lab5_walk() on the test program's own address space (4 KiB pages)")
lab5("walk-kernel", 15, "lab5_walk() on the kernel half: the direct map uses 2 MiB (or 1 GiB) pages (PTE_PS)")
lab5("walk-synthetic", 20, "lab5_walk() on hand-made tables: large pages, permissions of every level, not-present entries, non-canonical addresses")
lab5("map", 25, "lab5_map(): create missing tables (cleared, P|W|U), refuse large pages, leaf = pa | P | flags")
lab5("fault", 10, "stretch: lab5_page_fault() on a scratch address space", stretch=True)


@test("pagefault=lab: real programs on your demand-zero handler", points=10, stretch=True,
      group="pagefault", run=["lab5fault", "ls /bin | wc -l"], needs=["lab5fault"], timeout=60)
def _(c):
    if "lab5: pagefault=lab: your lab5_page_fault() refused a valid page fault" in c.log:
        # kernel/mm/vm.c switched back to its own handler at the first fault (see the handout)
        raise NotAttempted("lab5_page_fault() refuses even a plain access to a mapped page (as the starter code "
                           "does), so no program could run with it; `lab5test fault` shows why", label="not run")
    out = c.rs[0].stdout
    bad = [l for l in out.split("\n") if "FAIL" in l]
    if "LAB5FAULT summary: 0 failed" not in out:
        raise Fail("lab5fault (booted with pagefault=lab) reported problems:\n" +
                   "\n".join("    | " + l for l in (bad or out.split("\n")[-12:])) + kernel_report(c, "proc:"))
    c.rs[1].expect_exit(0)
    expect(c.rs[1].stdout.strip().isdigit() and int(c.rs[1].stdout) > 20,
           "`ls /bin | wc -l` under pagefault=lab printed %r" % c.rs[1].stdout)
