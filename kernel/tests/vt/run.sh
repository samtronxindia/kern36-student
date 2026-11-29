#!/bin/sh
# Virtual console tests (tty1..tty4, docs/io.md section 6):
#   kernel/tests/vt/run.sh [BUILD_DIR]                 (default /tmp/k36-vt)
# 1. host unit tests (ASan/UBSan): the terminal emulator of one console's screen
#    (kernel/drivers/vtemu.c) and the switch keys (kernel/drivers/vtkeys.c);
# 2. builds the boot disk and the normal root disk (/etc/inittab: a login on each console);
# 3. boots it twice and drives it over the serial line (tty1), the QEMU monitor's sendkey
#    and screendump (run_vt_tests.py): once with the PS/2 keyboard, once with no PS/2
#    controller and a USB keyboard only (UTM's default). Logins on two consoles, every
#    switch key, chvt, output to a console that is not shown, Ctrl+C / Ctrl+\ / Ctrl+D on
#    the active console only, vi and top surviving a switch, a viewer on tty2 stepping a
#    program on tty1 (pacing), logout and respawn;
# 4. fsck of the root disk.
# Prints PASS/FAIL lines and a summary; exit status 0 only if everything passed.
set -e
O=${1:-/tmp/k36-vt}
case "$O" in /*) ;; *) O="$(pwd)/$O" ;; esac
cd "$(dirname "$0")/../../.."
st=0
echo "== host unit tests"
make -s -C kernel/tests/vt/host O="$O" || st=1
echo "== build"
make -s O="$O" -j2 image >/dev/null
make -s O="$O" fsimage >/dev/null
for mode in ps2 usb; do
    echo "== in kern36: $mode keyboard"
    PYTHONDONTWRITEBYTECODE=1 python3 kernel/tests/vt/run_vt_tests.py "$O" $mode || st=1
done
echo "== fsck after the runs"
"$O/host/fsck.k36fs" "$O/k36fs.img" || st=1
[ $st = 0 ] && echo "ALL VT TESTS PASSED" || echo "SOME VT TESTS FAILED"
exit $st
