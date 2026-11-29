# Lab 7 (journaling) tests: host only, no kernel boot. Run:  make grade LAB=7 O=build
# Each test recovers one crashed image (labs/lab7/crashgen.c) with your k36fs-replay and
# compares the result with the reference recovery block for block, then runs fsck.k36fs.
# The same checks run with:  make -C labs/lab7 O=$PWD/build test
import os
import sys
from gradelib import *

LAB_TITLE = "Journaling"
SUBMIT = ["labs/lab7/recover.c"]

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import check  # noqa: E402

_built = {}


def build(c):
    if c.O not in _built:
        r = c.sh("make -s -C labs/lab7 O=%s all images 2>&1" % c.O, timeout=600)
        _built[c.O] = r
    r = _built[c.O]
    out = r.stdout + r.stderr
    if r.returncode != 0:
        errs = [l for l in out.split("\n") if "error" in l or "recover.c" in l][:25]
        raise Fail("labs/lab7 does not build:\n" + "\n".join("    | " + l for l in (errs or out.split("\n")[-25:])))


def image(name, points, hint, also=()):
    """One test: recover image `name` (and the images in `also`, which need the same check)."""
    @test("recover %s" % " + ".join((name,) + tuple(also)), points=points, host=True, hint=hint)
    def _(c):
        build(c)
        for n in (name,) + tuple(also):
            ok, msg = check.check_one(c.O, n)
            expect(ok, msg if not also else "%s: %s" % (n, msg))


image("clean", 5, "nothing to replay: change nothing, return 0")
image("one-txn", 10, "steps 1-5: read the jsb, scan, replay, mark the journal empty")
image("many-txns", 10, "replay every committed transaction in order")
image("no-commit", 10, "a transaction without a commit block is not committed")
image("torn-commit", 5, "a commit block with a bad checksum does not count (lab7_check_record); and the commit's "
      "whole-transaction CRC must match the blocks before it", also=("stale-body",))
image("bad-image", 10, "check every image against its descriptor tag; stop at the first bad transaction")
image("stale-records", 5, "records of an older transaction (owner != expected seq) are not part of the journal",
      also=("stale-revoke",))
image("revoke", 10, "pass 1 collects revokes; pass 2 skips an image revoked by a LATER transaction")
image("revoke-reuse", 5, "an image NEWER than the revoke of its block must still be replayed")
image("wrap", 10, "the log is circular: always advance with lab7_log_next")
image("jsb-torn", 5, "use a valid journal superblock copy even if the other one is damaged")
image("jsb-newest", 5, "of two valid copies, use the one with the higher generation")
image("checkpointed", 5, "after a checkpoint the log holds only old transactions: nothing to replay")
image("big-txn", 5, "a transaction can have several descriptor blocks; each is followed by its own images")
