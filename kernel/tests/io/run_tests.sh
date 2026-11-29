#!/bin/sh
# Run every I/O subsystem test:  kernel/tests/io/run_tests.sh [BUILD_DIR]   (default /tmp/io-build)
#  1. host-side unit tests (line discipline, bounded buffer) with ASan/UBSan
#  2. kernel with init=/bin/t_io, test programs, a fresh K36FS image
#  3. boot 1: every test incl. the interactive terminal ones (serial + PS/2 sendkey)
#  4. fsck.k36fs on the image; boot 2: persistence check; fsck again
# PASS/FAIL lines go to the terminal; serial logs are in BUILD_DIR/io-tests.log and io-persist.log.
set -e
O=${1:-/tmp/io-build}
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/../../.." && pwd)
cd "$TOP"
echo "== host unit tests"
make -s -C kernel/tests/io/host O="$O"
echo "== build"
make -s image O="$O" CMDLINE="init=/bin/t_io" -j2
make -s -C kernel/tests/io O="$O"
"$HERE/mkimage.sh" "$O"
echo "== boot 1"
st=0
python3 "$HERE/run_io_tests.py" "$O" || st=1
echo "== fsck after boot 1"
"$O/host/fsck.k36fs" "$O/k36fs.img" || st=1
echo "== boot 2 (persistence)"
python3 "$HERE/run_io_tests.py" "$O" --persist || st=1
echo "== fsck after boot 2"
"$O/host/fsck.k36fs" "$O/k36fs.img" || st=1
[ $st = 0 ] && echo "ALL I/O TESTS PASSED" || echo "SOME I/O TESTS FAILED"
exit $st
