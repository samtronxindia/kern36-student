#!/bin/sh
# Milestone-4 test suite: users, permissions, login, su, passwd, sudo.
#   user/tests/perm/run.sh [BUILD_DIR]        (default /tmp/perm-build)
# 1. builds the kernel, the userland and the permission test programs;
# 2. stages an image: the normal root filesystem (login on the console, the default
#    accounts root/root and student/student, sudo.conf "permit persist :wheel") plus
#    /tests/perm/perm_test;
# 3. boots it and drives the console over the serial port (run_perm_tests.py): login
#    failures and success, the shell as a hostile user, chmod/chown/chgrp, sudo (allow,
#    deny, nopass, persist, -u, -i, -s, -l, -k, -n, Ctrl+C, 3 failures, insecure or broken
#    sudo.conf), su, passwd, useradd/groupadd/usermod/userdel, and perm_test (the C test of
#    every kernel rule, ~200 checks incl. hostile-user, race and fuzz) as root;
# 4. fsck of the image after the clean halt.
# Prints PASS/FAIL lines and a summary; exit status 0 only if everything passed.
set -e
O=${1:-/tmp/perm-build}
cd "$(dirname "$0")/../../.."
make -s O="$O" -j8 >/dev/null
make -s -C user O="$(cd "$(dirname "$O")" && pwd)/$(basename "$O")" perm-tests-root >/dev/null
make -s fsimage O="$O" ROOTFS_EXTRA="$O/perm-tests-root" >/dev/null
st=0
python3 user/tests/perm/run_perm_tests.py "$O" || st=1
echo "== fsck after the run"
"$O/host/fsck.k36fs" "$O/k36fs.img" || st=1
[ $st = 0 ] && echo "ALL PERMISSION TESTS PASSED" || echo "SOME PERMISSION TESTS FAILED"
exit $st
