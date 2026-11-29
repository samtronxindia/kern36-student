#!/bin/sh
# Observation suite for scheduling and processes: the events of kinds 16-31, pacing (slow
# motion, steps, the never-hang guarantees), narrate, schedwatch, procwatch and the demos.
#   kernel/tests/observe-sched/run.sh [BUILD_DIR]        (default /tmp/k36-osched)
# 1. the host unit test of the sentences (user/lib/tracefmt_sched.c), host compiler;
# 2. builds the kernel, the userland and tr_pace (kernel/tests/observe-sched/Makefile);
# 3. stages an image with tr_pace in /ttest, boots it and drives the console over the
#    serial port (run_tests.py): kernel-level event and pacing checks (tr_pace), the
#    viewers on the demos, stepping with keys typed at the console, Ctrl+C while held,
#    policies switched at run time (fifo, rr, mlfq);
# 4. fsck of the image after the clean power-off.
# Prints PASS/FAIL lines and a summary; exit status 0 only if everything passed.
set -e
O=${1:-/tmp/k36-osched}
case "$O" in /*) ;; *) O="$(pwd)/$O" ;; esac
cd "$(dirname "$0")/../../.."
st=0
echo "== host unit test of the sentences"
make -s -C kernel/tests/observe-sched/host O="$O/osched-host" || st=1
make -s O="$O" -j2 >/dev/null
make -s -C kernel/tests/observe-sched TESTROOT="$O/osched-testroot" >/dev/null
make -s fsimage O="$O" ROOTFS_EXTRA="$O/osched-testroot" >/dev/null
echo "== in kern36"
PYTHONDONTWRITEBYTECODE=1 python3 kernel/tests/observe-sched/run_tests.py "$O" || st=1
echo "== fsck after the run"
"$O/host/fsck.k36fs" "$O/k36fs.img" || st=1
[ $st = 0 ] && echo "ALL OBSERVE-SCHED TESTS PASSED" || echo "SOME OBSERVE-SCHED TESTS FAILED"
exit $st
