#!/bin/sh
# Run the USB tests (kernel/drivers/usb, docs/usb.md) in QEMU: one PASS/FAIL line per test.
#   kernel/tests/usb/run.sh                       # every test, in O=/tmp/usb-build
#   kernel/tests/usb/run.sh utm_keyboard hubs     # only these
#   LOOPS=10 kernel/tests/usb/run.sh hotplug_loops
# Builds the boot image and the root filesystem in $O first (NOBUILD=1 skips that).
# Needs qemu-system-x86_64, OVMF, mtools, sgdisk, mkfs.vfat/fsck.vfat. Scratch images go
# to $O/usbtest/ (a few hundred MiB, sparse; delete it when done). Exit status 0 only if
# every selected test passed.
set -e
cd "$(dirname "$0")/../../.."
O=${O:-/tmp/usb-build}
if [ "${NOBUILD:-0}" != 1 ]; then
    make -s O=$O image >/dev/null
    make -s O=$O fsimage >/dev/null
fi
exec python3 kernel/tests/usb/run_usb_tests.py $O "$@" --loops ${LOOPS:-30}
