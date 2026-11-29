#!/bin/sh
# Kernel tracing test suite: strace, ktrace, dmesg and the k36_trace system calls.
#   kernel/tests/trace/run.sh [BUILD_DIR]        (default /tmp/k36-trace)
# 1. the host unit test of the event decoder (user/lib/tracefmt.c), host compiler;
# 2. builds the kernel, the userland and the test programs (kernel/tests/trace/Makefile);
# 3. stages an image with the test programs in /ttest and boots it, driving the console
#    over the serial port (run_trace_tests.py): strace of known programs (order, results,
#    -f, -c, -e, -p, set-user-ID), permissions as an ordinary user, buffer overflow,
#    tracing off, ktrace (page faults, context switches, timer, -c), dmesg;
# 4. fsck of the image after the clean power-off.
# Prints PASS/FAIL lines and a summary; exit status 0 only if everything passed.
set -e
O=${1:-/tmp/k36-trace}
case "$O" in /*) ;; *) O="$(pwd)/$O" ;; esac
cd "$(dirname "$0")/../../.."
st=0
echo "== host unit test of the decoder"
make -s -C kernel/tests/trace/host O="$O/trace-host" || st=1
make -s O="$O" -j2 >/dev/null
make -s -C kernel/tests/trace TESTROOT="$O/trace-testroot" >/dev/null
make -s fsimage O="$O" ROOTFS_EXTRA="$O/trace-testroot" >/dev/null
echo "== in kern36"
PYTHONDONTWRITEBYTECODE=1 python3 kernel/tests/trace/run_trace_tests.py "$O" || st=1
echo "== fsck after the run"
"$O/host/fsck.k36fs" "$O/k36fs.img" || st=1
[ $st = 0 ] && echo "ALL TRACE TESTS PASSED" || echo "SOME TRACE TESTS FAILED"
exit $st
