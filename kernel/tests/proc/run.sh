#!/bin/sh
# Run the process-core tests in QEMU and check the results.
#   kernel/tests/proc/run.sh [policy] [memory] [test ...]
#   e.g.  kernel/tests/proc/run.sh            # all rr tests, 512M
#         kernel/tests/proc/run.sh mlfq 256M
#         kernel/tests/proc/run.sh rr 4G t_fork t_exec
#   all:  for p in rr fifo mlfq; do kernel/tests/proc/run.sh $p; done
# EXTRA_CMDLINE=proctest=kthread also runs the in-kernel kernel-thread/mutex/condvar test.
# Uses O=/tmp/proc-build unless O is set. Exit status 0 only if every test passed.
set -e
cd "$(dirname "$0")/../../.."
O=${O:-/tmp/proc-build}
POLICY=${1:-rr}; MEM=${2:-512M}
[ $# -ge 2 ] && shift 2 || shift $#
TESTS="$*"
make -s O=$O -j8 kernel >/dev/null
make -s -C kernel/tests/proc TESTROOT=$O/testroot >/dev/null
INIT=init_$POLICY
if [ -n "$TESTS" ]; then
    printf '#!/ptest/t_init %s %s\n' "$POLICY" "$TESTS" > $O/testroot/ptest/init_custom
    chmod 755 $O/testroot/ptest/init_custom
    INIT=init_custom
fi
# Build the root filesystem image. `make fsimage` also runs `make user`; if the userland
# build is broken at the moment (another engineer's work in progress), stage by hand from
# rootfs/ + whatever $O/user-root holds + the test programs.
if ! make -s fsimage O=$O ROOTFS_EXTRA=$O/testroot >/dev/null 2>&1; then
    echo "note: 'make fsimage' failed (userland build?); staging the image by hand"
    make -s hosttools O=$O >/dev/null
    rm -rf $O/rootfs-stage && mkdir -p $O/rootfs-stage && cp -a rootfs/. $O/rootfs-stage/
    [ -d $O/user-root ] && cp -a $O/user-root/. $O/rootfs-stage/
    cp -a $O/testroot/. $O/rootfs-stage/
    rm -f $O/k36fs.img && truncate -s 64M $O/k36fs.img
    $O/host/mkfs.k36fs -L k36-root -d $O/rootfs-stage $O/k36fs.img >/dev/null
fi
rm -f $O/serial.log
timeout ${TIMEOUT:-900} make -s O=$O run-headless QEMU_MEM=$MEM \
    CMDLINE="init=/ptest/$INIT sched=$POLICY $EXTRA_CMDLINE" >/dev/null 2>&1 || true
grep -a -E "PROCTEST|^proc: |^proctest: |panic|PANIC|CPU EXCEPTION" $O/serial.log || true
if grep -a -q "PROCTEST SUMMARY.* pass=[1-9][0-9]* fail=0 " $O/serial.log && ! grep -a -q "proctest: .*FAILED" $O/serial.log && ! grep -a -q -E "panic|CPU EXCEPTION" $O/serial.log; then
    echo "RESULT: OK ($POLICY, $MEM)"
else
    echo "RESULT: FAILED ($POLICY, $MEM) - see $O/serial.log"
    exit 1
fi
