#!/bin/sh
# io-journal-crash: HOST-side demo. Boots kern36, writes files with fsync, kills QEMU as if
# the power failed, boots again and shows the journal replay (OSTEP 42).
#   sh user/demo/io-journal-crash.sh BUILD_DIR
# BUILD_DIR must hold a finished build whose fsimage includes /ios/io-fsync
# (see docs/observe-iosync.md).
[ $# -eq 1 ] || { echo "usage: $0 BUILD_DIR" >&2; exit 2; }
here=$(cd "$(dirname "$0")" && pwd)
exec python3 "$here/../../kernel/tests/observe-iosync/journal_crash_demo.py" "$1"
