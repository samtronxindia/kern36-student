#!/bin/sh
# Every ACPI test in one command (docs/acpi.md, section "Tests"):
#   kernel/tests/acpi/run_all.sh /tmp/<you>-acpi [SCENARIO...]
# 1. builds the kernel, boot disk and root filesystem image into the given O= directory,
# 2. runs the EC protocol test on the host (run_ec_test.sh),
# 3. boots every QEMU scenario of run_acpi_tests.py (two at a time) and prints PASS/FAIL
#    lines per scenario and per check.
# Exit status 0 only if everything passed. Needs qemu-system-x86_64, OVMF and iasl
# (apt-get install acpica-tools).
set -e
here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../../.." && pwd)
[ -n "$1" ] || { echo "usage: $0 O_DIR [SCENARIO...]" >&2; exit 2; }
O=$(mkdir -p "$1" && cd "$1" && pwd)
shift
command -v iasl >/dev/null || { echo "iasl not found: apt-get install acpica-tools" >&2; exit 2; }
echo "== build ($O)"
make -C "$top" O="$O" image fsimage -j2 > "$O/acpi-build.log" 2>&1 || { tail -30 "$O/acpi-build.log"; exit 1; }
echo "== EC protocol (host)"
if sh "$here/run_ec_test.sh" "$O/ec-test"; then echo "PASS ec-protocol"; ec=0; else echo "FAIL ec-protocol"; ec=1; fi
echo "== QEMU scenarios"
set +e
python3 "$here/run_acpi_tests.py" "$O" "$@"
q=$?
[ $ec -eq 0 ] && [ $q -eq 0 ] && echo "ALL ACPI TESTS PASSED" && exit 0
echo "SOME ACPI TESTS FAILED"
exit 1
