#!/bin/sh
# Tests of kern36's wget: on the Linux host, then inside kern36 under QEMU (user networking).
#   extras/wget/tests/run.sh [O_DIR]        (default O_DIR: build; run from anywhere)
# Builds kern36, the image and the extras in O_DIR, starts local HTTP/HTTPS test servers
# (ports 18420-18429) with a private test CA, and runs the checks of
# extras/httpclient/tests/run_tests.py. Prints PASS/FAIL per check and a total; exit status 1
# if anything failed. Needs python3, openssl and qemu-system-x86_64 with OVMF.
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/../../.." && pwd)
O=${1:-$TOP/build}
mkdir -p "$O"
exec python3 -I "$TOP/extras/httpclient/tests/run_tests.py" wget "$(cd "$O" && pwd)"
