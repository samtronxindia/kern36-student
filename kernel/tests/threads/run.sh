#!/bin/sh
# Run the thread tests in QEMU and check the results.
#   kernel/tests/threads/run.sh [policy] [memory] [test ...]
#   e.g.  kernel/tests/threads/run.sh                 # all rr tests, 512M
#         kernel/tests/threads/run.sh mlfq
#         kernel/tests/threads/run.sh rr 512M th_race th_leak
#   all:  for p in rr fifo mlfq; do kernel/tests/threads/run.sh $p; done
# Uses O=/tmp/threads-build unless O is set. Exit status 0 only if every test passed and
# the serial log has no panic, no unexpected "killed by SIG" and no "out of memory".
set -e
cd "$(dirname "$0")/../../.."
O=${O:-/tmp/threads-build}
POLICY=${1:-rr}; MEM=${2:-512M}
[ $# -ge 2 ] && shift 2 || shift $#
TESTS="$*"
make -s O=$O -j2 kernel >/dev/null
make -s O=$O -j2 user >/dev/null
make -s -C kernel/tests/threads O=$O TESTROOT=$O/testroot >/dev/null
INIT=init_$POLICY
if [ -n "$TESTS" ]; then
    printf '#!/ttest/th_run %s %s\n' "$POLICY" "$TESTS" > $O/testroot/ttest/init_custom
    chmod 755 $O/testroot/ttest/init_custom
    INIT=init_custom
fi
make -s fsimage O=$O ROOTFS_EXTRA=$O/testroot >/dev/null
rm -f $O/serial.log
timeout ${TIMEOUT:-1500} make -s O=$O run-headless QEMU_MEM=$MEM \
    CMDLINE="init=/ttest/$INIT sched=$POLICY net=off $EXTRA_CMDLINE" >/dev/null 2>&1 || true
grep -a -E "THRTEST (PASS|FAIL|SUMMARY)|^proc: |panic|PANIC|CPU EXCEPTION|out of memory" $O/serial.log || true
# th_segv and th_exit kill processes with SIGSEGV on purpose (the kernel logs them); any
# other "killed by" line is a failure.
BAD=$(grep -a "killed by SIG" $O/serial.log | grep -v -E "\((th_segv|th_exit)\)" || true)
if grep -a -q "THRTEST SUMMARY.* pass=[1-9][0-9]* fail=0 " $O/serial.log && [ -z "$BAD" ] &&
   ! grep -a -q -E "panic|PANIC|CPU EXCEPTION|out of memory" $O/serial.log; then
    echo "RESULT: OK ($POLICY, $MEM)"
else
    [ -n "$BAD" ] && echo "unexpected: $BAD"
    echo "RESULT: FAILED ($POLICY, $MEM) - see $O/serial.log"
    exit 1
fi
