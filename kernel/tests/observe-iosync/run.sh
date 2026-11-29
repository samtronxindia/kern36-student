#!/bin/sh
# observe-iosync test suite: lockwatch, iowatch, the sync-* and io-* demos, and the raw events
# of kinds 48-63 (locks, condition variables, pipes, disk requests, the K36FS journal).
#   kernel/tests/observe-iosync/run.sh [BUILD_DIR]        (default /tmp/k36-iosync-t)
# 1. the host unit test of the sentence formatter (user/lib/tracefmt_iosync.c);
# 2. builds the kernel, the userland, the demos and test programs (kernel/tests/observe-iosync/
#    Makefile) and stages them in /ios on the image;
# 3. boots it and drives the console over the serial port (run_ios_tests.py);
# 4. fsck of the image after the clean power-off;
# 5. io-journal-crash: journal_crash_demo.py kills QEMU after fsynced writes, boots again and
#    checks "replaying N journal transactions", the files and fsck;
# 6. the cost when off: getpid instruction count with QEMU -icount shift=0 (bench.py).
# Prints PASS/FAIL lines and a summary; exit status 0 only if everything passed.
set -e
O=${1:-/tmp/k36-iosync-t}
case "$O" in /*) ;; *) O="$(pwd)/$O" ;; esac
cd "$(dirname "$0")/../../.."
st=0
echo "== host unit test of the formatter"
make -s -C kernel/tests/observe-iosync/host O="$O/ios-host" || st=1
make -s O="$O" -j2 >/dev/null
make -s -C user O="$O" >/dev/null
make -s -C kernel/tests/observe-iosync O="$O" TESTROOT="$O/ios-root" >/dev/null
make -s fsimage O="$O" ROOTFS_EXTRA="$O/ios-root" >/dev/null
echo "== in kern36"
PYTHONDONTWRITEBYTECODE=1 python3 kernel/tests/observe-iosync/run_ios_tests.py "$O" || st=1
echo "== fsck after the run"
"$O/host/fsck.k36fs" "$O/k36fs.img" || st=1
echo "== io-journal-crash (host side: kill QEMU, boot again, journal replayed)"
PYTHONDONTWRITEBYTECODE=1 python3 kernel/tests/observe-iosync/journal_crash_demo.py "$O" || st=1
echo "== the cost when off"
PYTHONDONTWRITEBYTECODE=1 python3 kernel/tests/observe-iosync/bench.py "$O" || st=1
[ $st = 0 ] && echo "ALL OBSERVE-IOSYNC TESTS PASSED" || echo "SOME OBSERVE-IOSYNC TESTS FAILED"
exit $st
