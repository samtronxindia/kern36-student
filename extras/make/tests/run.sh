#!/bin/sh
# run.sh [O_DIR] - tests for the `make` package (pdpmake). From any directory:
#   sh extras/make/tests/run.sh [/tmp/make-build]
# 1. builds kern36 and the package (O_DIR, default /tmp/make-build);
# 2. runs tests/suite.sh on the Linux host with the new make (it uses kern36's own cc,
#    which also runs on Linux), and with the host's make as a reference;
# 3. boots kern36 with the new make installed as /usr/bin/make and runs the same suite there
#    (as root and as the unprivileged user), plus the timestamp-resolution probe;
# 4. greps the serial log for kills, panics and out-of-memory.
# One PASS/FAIL line per group, a total at the end, exit status 1 if anything failed.
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/../../.." && pwd)
O=${1:-/tmp/make-build}
STAGE=$O/make-stage
total=0; failed=0
res() { total=$((total + 1)); if [ "$1" = ok ]; then echo "PASS $2"; else echo "FAIL $2"; failed=$((failed + 1)); fi; }
cd "$TOP" || exit 2

echo "== build"
{ make -j2 O=$O && make fsimage O=$O && make extras O=$O; } > $O.build.log 2>&1 \
    && res ok "build kern36 and the make package (log $O.build.log)" || { res bad "build (see $O.build.log)"; exit 1; }
PROG=$O/extras/make/prog
[ -f $PROG ] && res ok "make binary built" || res bad "make binary built"
ls $O/extras-repo/make_*_x86_64.k36pkg > /dev/null 2>&1 && res ok "package make_*.k36pkg exists in the repository" || res bad "package exists"
export KCC_SYSROOT=$O/user-root
HOSTCC=$O/user-root/bin/cc

echo "== host: make (pdpmake, kern36 binary running on Linux)"
sh $HERE/suite.sh $PROG $HOSTCC pdp > $O/make-host.log 2>&1
grep -v '^PASS' $O/make-host.log
t=$(tail -n 1 $O/make-host.log); echo "   $t"
case $t in *"fail=0 "*) res ok "host suite with pdpmake: $t";; *) res bad "host suite with pdpmake: $t";; esac

echo "== host: reference make (comparison)"
if command -v make > /dev/null 2>&1; then
    sh $HERE/suite.sh make $HOSTCC ref > $O/make-ref.log 2>&1
    grep -v '^PASS' $O/make-ref.log
    t=$(tail -n 1 $O/make-ref.log); echo "   $t"
    case $t in *"fail=0 "*) res ok "host suite with the host's make (same Makefiles): $t";; *) res bad "host suite with the host's make: $t";; esac
    # the checks both runs executed must agree
    grep '^PASS' $O/make-ref.log | sort > $O/make-ref.pass
    grep '^PASS' $O/make-host.log | sort > $O/make-host.pass
    if [ -z "$(comm -23 $O/make-ref.pass $O/make-host.pass)" ]; then res ok "every check that the host's make passes, pdpmake passes"; else res bad "differences: $(comm -23 $O/make-ref.pass $O/make-host.pass)"; fi
else echo "   (no host make installed: comparison skipped)"; fi

echo "== host: timestamp probe"
D=$(mktemp -d /tmp/mkprobe.XXXXXX)
( cd $D && $HOSTCC $HERE/mtime.c -o mt && ./mt 100 )

echo "== kern36"
rm -rf $STAGE && mkdir -p $STAGE/usr/bin $STAGE/usr/share/mktest $STAGE/home
cp $PROG $STAGE/usr/bin/make && chmod 755 $STAGE/usr/bin/make
cp $HERE/suite.sh $HERE/mtime.c $STAGE/usr/share/mktest/
make fsimage O=$O ROOTFS_EXTRA=$STAGE > $O.fsimage.log 2>&1 && res ok "image with /usr/bin/make" || { res bad "image (see $O.fsimage.log)"; exit 1; }
cat > $O/make-k36.script <<'X'
send echo MARK-$((40+2))
expect MARK-42
send which make cc
expect /usr/bin/make
send make --version 2>&1 | head -2; make -n -f /nonexistent 2>&1; echo RC-$?
expect RC-[0-9]+
send mkdir /tmp/mt && cd /tmp/mt && cc /usr/share/mktest/mtime.c -o mt && ./mt 100; echo MTDONE-$?
expect MTDONE-[0-9]+
send cd /tmp && sh /usr/share/mktest/suite.sh /usr/bin/make /bin/cc pdp > /tmp/mk.log 2>&1; echo SUITEDONE-$?
expect SUITEDONE-[0-9]+
send cat /tmp/mk.log
expect TOTAL pass=[0-9]+ fail=[0-9]+ skip=[0-9]+
sleep 1
quit
X
timeout 900 python3 user/tools/k36serial.py $O $O/make-k36.script > $O/make-k36.out 2>&1
rc=$?
LOG=$O/serial-session.log
sed -n '/mtime:/p' $LOG | head -1
grep -E '^(FAIL|SKIP)' $LOG | sed 's/\r$//' | sort -u
t=$(grep -o 'TOTAL pass=[0-9]* fail=[0-9]* skip=[0-9]*' $LOG | tail -n 1)
echo "   $t"
if [ $rc -eq 0 ]; then case $t in *"fail=0 "*) res ok "in-kern36 suite as root: $t";; *) res bad "in-kern36 suite as root: ${t:-no total}";; esac
else res bad "in-kern36 run (k36serial exit $rc, see $O/make-k36.out)"; fi
grep -q 'mtime: 100 files' $LOG && ! grep -q 'ALWAYS ZERO\|backwards [1-9]' $LOG && res ok "kern36 file times have sub-second resolution and never go backwards" || res bad "kern36 file times"
# a second boot as the unprivileged user
cat > $O/make-k36-user.script <<'X'
send echo MARK-$((40+2))
expect MARK-42
send cd /tmp && sh /usr/share/mktest/suite.sh /usr/bin/make /bin/cc pdp > /tmp/mk.log 2>&1; echo SUITEDONE-$?
expect SUITEDONE-[0-9]+
send cat /tmp/mk.log
expect TOTAL pass=[0-9]+ fail=[0-9]+ skip=[0-9]+
sleep 1
quit
X
K36_LOGIN=student:student timeout 900 python3 user/tools/k36serial.py $O $O/make-k36-user.script > $O/make-k36-user.out 2>&1
rc=$?
LOG2=$O/serial-session.log
grep -E '^(FAIL|SKIP)' $LOG2 | sed 's/\r$//' | sort -u
t=$(grep -o 'TOTAL pass=[0-9]* fail=[0-9]* skip=[0-9]*' $LOG2 | tail -n 1)
echo "   $t"
if [ $rc -eq 0 ]; then case $t in *"fail=0 "*) res ok "in-kern36 suite as student: $t";; *) res bad "in-kern36 suite as student: ${t:-no total}";; esac
else res bad "in-kern36 run as student (k36serial exit $rc)"; fi
for f in $LOG $LOG2; do
    if grep -q -E 'killed by SIG|panic|out of memory' $f; then res bad "serial log $(basename $f): killed/panic/out of memory"; grep -E 'killed by SIG|panic|out of memory' $f | head -3; else res ok "serial log clean (no kill, panic, out of memory)"; fi
done
pgrep -f "qemu-system.*$O" > /dev/null && { echo "WARNING: qemu still running"; }
rm -rf $D
echo "TOTAL $((total - failed))/$total groups passed"
[ $failed -eq 0 ]
