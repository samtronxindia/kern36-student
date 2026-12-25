#!/bin/sh
# extras/libarchive/tests/run.sh [O_DIR] - build tar and unzip, test them on Linux and inside
# kern36. Default O_DIR: /tmp/tar-build.
#   1. builds kern36, the image and the extras repository
#   2. runs suite.sh on Linux with the kern36 binaries (they run there directly)
#   3. boots kern36, installs both with "pkg install", runs suite.sh as root and as student
# QEMU_MEM (for example 256M) is passed on if set. Exits 1 if anything failed.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/../../.." && pwd)
O=${1:-/tmp/tar-build}
case $O in /*) ;; *) O=$(pwd)/$O ;; esac
WORK=$(mktemp -d /tmp/tar-tests.XXXXXX)
trap 'rm -rf "$WORK"' EXIT
pass=0 fail=0
check() { n=$1; shift; if "$@"; then pass=$((pass + 1)); echo "PASS $n"; else fail=$((fail + 1)); echo "FAIL $n"; fi; }

( cd "$TOP" && make -j2 O="$O" && make fsimage KEEP_PKGS=0 O="$O" && make extras O="$O" ) >"$WORK/build.log" 2>&1 ||
    { tail -30 "$WORK/build.log"; echo "FAIL build"; exit 1; }
S=$WORK/stage/usr/share/tar-tests
mkdir -p "$S" "$WORK/bin"
python3 "$HERE/mkfixtures.py" "$S/fx" || exit 1
cp "$HERE/suite.sh" "$S/"; cp -r "$O/extras-repo" "$S/repo"; chmod -R a+rX "$S"

ln -s "$O/extras/tar/prog" "$WORK/bin/tar"; ln -s "$O/extras/unzip/prog" "$WORK/bin/unzip"
PATH=$WORK/bin:$PATH sh "$S/suite.sh" "$S/fx" "$WORK/w" >"$WORK/host.log"
grep -v T-PASS "$WORK/host.log"
check host-suite grep -q '^T-TOTAL .* fail=0$' "$WORK/host.log"

( cd "$TOP" && make fsimage KEEP_PKGS=0 O="$O" ROOTFS_EXTRA="$WORK/stage" ) >"$WORK/img.log" 2>&1 ||
    { tail "$WORK/img.log"; echo "FAIL image"; exit 1; }
cat >"$WORK/serial.txt" <<'EOF'
send which tar unzip || echo NONE-YET-$((6*7))
expect NONE-YET-42
send pkg add-repo /usr/share/tar-tests/repo /usr/share/tar-tests/repo/kern36-extras.pub; pkg update; pkg -y install tar unzip; echo PKG-RC-$?-$((6*7))
expect PKG-RC-[0-9]+-42
send pkg verify tar unzip && man tar | head -4 && man unzip | head -4 && test -f /usr/share/doc/tar/LICENSE && echo INST-OK-$((6*7)); echo INFO-$((6*7))
expect INFO-42
send sh /usr/share/tar-tests/suite.sh /usr/share/tar-tests/fx /tmp/w; echo ROOT-END-$((6*7))
expect ROOT-END-42
send rm -f /tmp/escaped*; su student -c "sh /usr/share/tar-tests/suite.sh /usr/share/tar-tests/fx /tmp/ws"; echo STUDENT-END-$((6*7))
expect STUDENT-END-42
quit
EOF
timeout 1500 python3 "$TOP/user/tools/k36serial.py" "$O" "$WORK/serial.txt" >"$WORK/k36.out" 2>&1
check kern36-session test $? -eq 0
tr -d '\r' <"$O/serial-session.log" >"$O/tar-tests-serial.log"
LOG=$O/tar-tests-serial.log
grep 'T-FAIL\|T-TOTAL' "$LOG"
check kern36-pkg-install grep -q '^PKG-RC-0-42' "$LOG"
check kern36-verify-man-licence grep -q '^INST-OK-42' "$LOG"
check kern36-suite-root-and-student test "$(grep -c '^T-TOTAL .* fail=0$' "$LOG")" -eq 2
for p in 'killed by SIG' 'panic' 'out of memory'; do
    check "kern36-no-$(echo $p | tr ' ' -)" sh -c "! grep -q '$p' '$LOG'"
done
echo "TOTAL: $pass passed, $fail failed (serial log: $LOG)"
[ "$fail" -eq 0 ]
