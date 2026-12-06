#!/bin/bash
# Tests for pgrep AND pkill (they share their code). Usage: extras/pgrep/tests/run.sh [O_DIR]
# Builds, runs the host checks, then boots kern36 under QEMU (as root, as student, and a
# boot as the real student login) and checks the shell-visible results. One line per check.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/../../.." && pwd)
O=${1:-/tmp/pgrep-build}
STAGE=$O/pgrep-stage
PASS=0; FAIL=0
ok()  { echo "PASS $1"; PASS=$((PASS+1)); }
bad() { echo "FAIL $1${2:+: $2}"; FAIL=$((FAIL+1)); }

cd "$TOP" || exit 3
(make -j2 O="$O" && make fsimage O="$O" && make extras O="$O") >"$O.build.log" 2>&1 || { echo "FAIL build (see $O.build.log)"; exit 1; }
PG=$O/extras/pgrep/prog; PK=$O/extras/pkill/prog

# ---- host: the programs fail cleanly where there is no k36_procinfo, usage, the matcher
out=$($PG sleep 2>&1); rc=$?
[ $rc = 3 ] && [[ $out == *"kern36 only"* ]] && ok "host pgrep on Linux: clear message, exit 3" || bad "host pgrep on Linux" "rc=$rc $out"
out=$($PK -9 sleep 2>&1); rc=$?
[ $rc = 3 ] && [[ $out == *"kern36 only"* ]] && ok "host pkill on Linux: clear message, exit 3" || bad "host pkill on Linux" "rc=$rc $out"
out=$($PG 2>&1); rc=$?; [ $rc = 2 ] && [[ $out == usage:* ]] && ok "host pgrep without pattern: usage, exit 2" || bad "host pgrep no pattern" "rc=$rc"
out=$($PK 2>&1); rc=$?; [ $rc = 2 ] && [[ $out == usage:* ]] && ok "host pkill without pattern: usage, exit 2" || bad "host pkill no pattern" "rc=$rc"
out=$($PG -Z x 2>&1); rc=$?; [ $rc = 2 ] && ok "host pgrep unknown option: exit 2" || bad "host pgrep -Z" "rc=$rc"
out=$($PK -Z x 2>&1); rc=$?; [ $rc = 2 ] && ok "host pkill unknown option: exit 2" || bad "host pkill -Z" "rc=$rc"
out=$($PG -f x 2>&1); rc=$?; [ $rc = 2 ] && [[ $out == *"command line"* ]] && ok "host pgrep -f refused with a message" || bad "host pgrep -f" "rc=$rc $out"
out=$($PG -a x 2>&1); rc=$?; [ $rc = 2 ] && ok "host pgrep -a refused" || bad "host pgrep -a" "rc=$rc"
out=$($PK -f x 2>&1); rc=$?; [ $rc = 2 ] && ok "host pkill -f refused" || bad "host pkill -f" "rc=$rc"
out=$($PG -u nosuchuser x 2>&1); rc=$?; [ $rc = 2 ] && [[ $out == *"invalid user"* ]] && ok "host unknown user: exit 2" || bad "host -u nosuchuser" "rc=$rc $out"
out=$($PG -n -o x 2>&1); rc=$?; [ $rc = 2 ] && ok "host -n with -o: exit 2" || bad "host -n -o" "rc=$rc"
out=$($PG a b 2>&1); rc=$?; [ $rc = 2 ] && ok "host two patterns: exit 2" || bad "host two patterns" "rc=$rc"
out=$($PK -FOO x 2>&1); rc=$?; [ $rc = 2 ] && [[ $out == *"unknown signal"* ]] && ok "host pkill invalid signal: exit 2" || bad "host pkill -FOO" "rc=$rc $out"
out=$($PK -s NOSUCH x 2>&1); rc=$?; [ $rc = 2 ] && ok "host pkill -s invalid: exit 2" || bad "host pkill -s NOSUCH" "rc=$rc"
out=$($PG -d 2>&1); rc=$?; [ $rc = 2 ] && ok "host -d without argument: exit 2" || bad "host -d" "rc=$rc"
out=$($PG -l 2>&1 </dev/null); rc=$?; [ $rc = 2 ] && ok "host pgrep -l without pattern: exit 2" || bad "host -l alone" "rc=$rc"
out=$($PK -l x 2>&1); rc=$?; [ $rc = 2 ] && ok "host pkill -l is not an option: exit 2" || bad "host pkill -l" "rc=$rc"

mt=$O/pgrep-match-test
gcc -std=gnu11 -O2 -Wall -Wextra -Werror -ffreestanding -nostdinc -isystem "$TOP/user/include" \
    -fno-stack-protector -fno-pie -fno-pic -DK36_LIBC -nostdlib -static -no-pie \
    -Wl,-Ttext-segment=0x400000 -o "$mt" "$O/user/crt/crt0.o" "$HERE/match_test.c" "$TOP/extras/common/pmatch.c" \
    "$O/user/libk36util.a" "$O/user/libk36c.a" 2>"$O.mt.log"
if [ -x "$mt" ]; then
    out=$("$mt"); rc=$?
    [ $rc = 0 ] && ok "host matcher unit test ($out)" || bad "host matcher unit test" "$out"
else bad "matcher unit test did not build" "$(cat "$O.mt.log")"; fi

# ---- kern36
rm -rf "$STAGE"; mkdir -p "$STAGE/usr/bin"
cp "$PG" "$STAGE/usr/bin/pgrep"; cp "$PK" "$STAGE/usr/bin/pkill"
make fsimage O="$O" ROOTFS_EXTRA="$STAGE" >>"$O.build.log" 2>&1 || { bad "fsimage with the packages"; echo "total: $PASS passed, $FAIL failed"; exit 1; }

# Shell helper: t NAME GOT WANT prints R:NAME:PASS or R:NAME:FAIL got[..] want[..].
HELP='t(){ if [ "$2" = "$3" ]; then echo "R:$1:PASS"; else echo "R:$1:FAIL got[$2] want[$3]"; fi; }'
cat >"$O/pgrep-root.txt" <<EOS
send $HELP
send sleep 900 & A=\$!
send sleep 901 & B=\$!
send sleep 902 & C=\$!
send /bin/spin 900 >/dev/null & S=\$!
send cp /bin/sleep /tmp/zproc; /tmp/zproc 903 & R=\$!
send sleep 1
send t find-all "\$(pgrep sleep | tr '\\n' ' ')" "\$A \$B \$C "
send t find-exact "\$(pgrep -x sleep | tr '\\n' ' ')" "\$A \$B \$C "
send t exact-partial "\$(pgrep -x slee; echo rc\$?)" "rc1"
send t substring "\$(pgrep -c lee)" "3"
send t count "\$(pgrep -c sleep)" "3"
send t count-exit "\$(pgrep -c sleep >/dev/null; echo \$?)" "0"
send t count-none "\$( (pgrep -c nosuchproc; echo rc\$?) | tr '\\n' ' ')" "0 rc1 "
send t newest "\$(pgrep -n sleep)" "\$C"
send t oldest "\$(pgrep -o sleep)" "\$A"
send t newest-x "\$(pgrep -nx spin)" "\$S"
send t list "\$(pgrep -l -n sleep)" "\$C sleep"
send t list-all "\$(pgrep -l spin)" "\$S spin"
send t delim "\$(pgrep -d, sleep)" "\$A,\$B,\$C"
send t delim-multi "\$(pgrep -d ', ' sleep)" "\$A, \$B, \$C"
send t icase "\$(pgrep -ic SLEEP)" "3"
send t case-sensitive "\$(pgrep SLEEP; echo rc\$?)" "rc1"
send t invert "\$(pgrep -v sleep | grep -c -w -e \$A -e \$B -e \$C)" "0"
send n1=\$(pgrep -c .); n2=\$(pgrep -vc sleep); t invert-count "\$((n2 + 3))" "\$n1"
send t invert-x "\$(pgrep -vx sleep | grep -c -w \$A)" "0"
send t regex-anchors "\$(pgrep -c '^sl.*p\$')" "3"
send t regex-set "\$(pgrep -c 'sl[a-z]+p')" "3"
send t regex-neg "\$(pgrep '[^s]leep'; echo rc\$?)" "rc1"
send t regex-alt "\$(pgrep -c 'zzz|^sleep\$|yyy')" "3"
send t regex-plus-q "\$(pgrep -c 'sle?e+p')" "3"
send t user-root "\$(pgrep -u root sleep | tr '\\n' ' ')" "\$A \$B \$C "
send t user-0 "\$(pgrep -u 0 -c sleep)" "3"
send t user-student "\$(pgrep -u student sleep; echo rc\$?)" "rc1"
send t user-list "\$(pgrep -u student,root -c sleep)" "3"
send t user-nopattern "\$(pgrep -u root | grep -c -w \$A)" "1"
send t user-bad "\$(pgrep -u nosuchuser sleep 2>/dev/null; echo rc\$?)" "rc2"
send t ppid "\$(pgrep -P \$\$ -x sleep | tr '\\n' ' ')" "\$A \$B \$C "
send t no-match-silent "\$(pgrep nosuchproc)" ""
send t no-match-exit "\$(pgrep nosuchproc >/dev/null; echo \$?)" "1"
send t self-pgrep "\$(pgrep pgrep; echo rc\$?)" "rc1"
send t self-pgrep-x "\$(pgrep -x pgrep; echo rc\$?)" "rc1"
send t self-pkill "\$(pkill pkill; echo rc\$?)" "rc1"
send t self-pkill-c "\$( (pkill -c 'pk.*l'; echo rc\$?) | tr '\\n' ' ')" "0 rc1 "
send t usage-nopat "\$(pgrep 2>/dev/null; echo rc\$?)" "rc2"
send t usage-badopt "\$(pgrep -Z sleep 2>/dev/null; echo rc\$?)" "rc2"
send t usage-text "\$(pgrep -Z sleep 2>&1 | grep -c '^usage: pgrep')" "1"
send t pkill-usage "\$(pkill 2>/dev/null; echo rc\$?)" "rc2"
send t pkill-badopt "\$(pkill -Z sleep 2>/dev/null; echo rc\$?)" "rc2"
send t f-refused "\$(pgrep -f sleep 2>/dev/null; echo rc\$?)" "rc2"
send t alive-after-usage "\$(pgrep -c sleep)" "3"
send t badsig "\$(pkill -s NOSUCH sleep 2>/dev/null; echo rc\$?)" "rc2"
send t badsig2 "\$(pkill -FOO sleep 2>/dev/null; echo rc\$?)" "rc2"
send t badsig3 "\$(pkill -99 sleep 2>/dev/null; echo rc\$?)" "rc2"
send t badsig-alive "\$(pgrep -c sleep)" "3"
send t sig0 "\$(pkill -0 sleep; echo rc\$?)" "rc0"
send t sig0-alive "\$(pgrep -c sleep)" "3"
send t pkill-newest "\$(pkill -n -x sleep; echo rc\$?)" "rc0"
send wait \$C
send t newest-gone "\$(pgrep -x sleep | tr '\\n' ' ')" "\$A \$B "
send sleep 900 & C=\$!
send t pkill-oldest "\$(pkill -9 -o -x sleep; echo rc\$?)" "rc0"
send wait \$A
send t oldest-gone "\$(pgrep -x sleep | tr '\\n' ' ')" "\$B \$C "
send t pkill-s-term "\$(pkill -s TERM -x sleep; echo rc\$?)" "rc0"
send wait \$B \$C
send t term-gone "\$(pgrep -x sleep; echo rc\$?)" "rc1"
send t term-ps "\$(ps | grep -c ' sleep')" "0"
send t spin-still "\$(pgrep -x spin)" "\$S"
send t root-still "\$(pgrep -x zproc)" "\$R"
send t pkill-nomatch "\$(pkill nosuchproc; echo rc\$?)" "rc1"
send sleep 900 & A=\$!
send sleep 900 & B=\$!
send t pkill-KILL "\$(pkill -KILL -x sleep; echo rc\$?)" "rc0"
send wait \$A \$B
send t kill-gone "\$(pgrep -c -x sleep)" "0"
send sleep 900 & A=\$!
send t pkill-SIGKILL "\$(pkill -SIGKILL -x sleep; echo rc\$?)" "rc0"
send wait \$A
send sleep 900 & A=\$!
send t pkill-s9 "\$(pkill -s 9 -x sleep; echo rc\$?)" "rc0"
send wait \$A
send t s9-gone "\$(pgrep -c -x sleep)" "0"
send sleep 900 & A=\$!
send t pkill-default "\$(pkill sleep; echo rc\$?)" "rc0"
send wait \$A
send sleep 900 & A=\$!
send sleep 900 & B=\$!
send t pkill-c "\$( (pkill -9 -c -x sleep; echo rc\$?) | tr '\\n' ' ')" "2 rc0 "
send wait \$A \$B
send t pkill-v-safe "\$(pkill -0 -c -v -x nosuchname >/dev/null; echo ok)" "ok"
send t spin-after-v "\$(pgrep -x spin)" "\$S"
send P=; i=0; while [ \$i -lt 50 ]; do sleep 900 & P="\$P \$!"; i=\$((i+1)); done
send sleep 1
send t many-found "\$(pgrep -c -x sleep)" "50"
send t many-lines "\$(pgrep -x sleep | wc -l)" "50"
send t many-kill "\$(pkill -x sleep; echo rc\$?)" "rc0"
send wait \$P
send t many-gone "\$(pgrep -c -x sleep)" "0"
send t many-ps "\$(ps | grep -c ' sleep')" "0"
send /bin/napper 100000 >/dev/null & N=\$!
send sleep 1
send t napper "\$(pgrep -x napper)" "\$N"
send pkill -9 napper; pkill -9 spin
send wait \$N \$S
send t napper-spin-gone "\$(pgrep -c 'napper|^spin')" "0"
send t ps-ok "\$(ps | grep -c ' ps')" "1"
send su -c 'sleep 900 & sleep 901 &' student
send sleep 2
send t student-sleeps "\$(pgrep -u student -c -x sleep)" "2"
send t user-student-x "\$(pgrep -u student -x sleep | wc -l)" "2"
send t root-sleeps-none "\$(pgrep -u root -x sleep; echo rc\$?)" "rc1"
send su -c 'pkill -9 -x zproc; echo rc\$?' student > /tmp/stu0.out 2>&1
send t student-msg-text "\$(grep -c 'pkill: killing pid [0-9]* (zproc) failed: Operation not permitted' /tmp/stu0.out)" "1"
send t student-rc3 "\$(tail -1 /tmp/stu0.out)" "rc3"
send t student-cannot-kill "\$(pgrep -x zproc)" "\$R"
send su -c 'pkill -x zproc >/dev/null 2>&1; echo \$?' student > /tmp/stu.out
send t student-kill-rc "\$(cat /tmp/stu.out)" "3"
send su -c 'pkill -c zproc' student > /tmp/stu.out 2>&1
send t student-kill-msg "\$(grep -c 'Operation not permitted' /tmp/stu.out)" "1"
send su -c 'pkill -x zproc 2>&1 | grep -c "pkill: killing pid"' student > /tmp/stu.out
send t student-msg-format "\$(cat /tmp/stu.out)" "1"
send su -c 'pkill -x sleep; echo rc\$?' student > /tmp/stu.out 2>&1
send sleep 1
send t student-kills-own "\$(pgrep -c -x sleep)" "0"
send t student-own-rc "\$(cat /tmp/stu.out)" "rc0"
send su -c 'sleep 900 & sleep 901 &' student
send /tmp/zproc 904 &
send sleep 2
send rm -f /tmp/stu.out
send su -c 'pkill -9 -x "sleep|zproc" > /tmp/stu.out 2>&1; echo rc\$? >> /tmp/stu.out' student
send sleep 1
send t student-mixed-msgs "\$(grep -c 'Operation not permitted' /tmp/stu.out)" "2"
send t student-mixed-rc "\$(tail -1 /tmp/stu.out)" "rc0"
send t student-mixed-own-gone "\$(pgrep -c -x sleep)" "0"
send t student-mixed-root-alive "\$(pgrep -c -x zproc)" "2"
send pkill -9 zproc
send wait \$R
send echo H\$((1+2))
expect H3
send dmesg | grep -c -e 'killed by SIG' -e panic -e 'out of memory'
send echo DONE\$((20+2))
expect DONE22
quit
EOS
timeout 400 python3 "$TOP/user/tools/k36serial.py" "$O" "$O/pgrep-root.txt" >"$O/pgrep-root.out" 2>&1
cp "$O/serial-session.log" "$O/pgrep-root-session.log"
tr -d '\r' <"$O/pgrep-root-session.log" | grep -aoE 'R:[A-Za-z0-9_-]+:(PASS|FAIL.*)' >"$O/pgrep-results.txt"
nres=0
while IFS= read -r line; do
    name=${line#R:}; name=${name%%:*}
    nres=$((nres+1))
    if [[ $line == *:PASS ]]; then ok "kern36 $name"; else bad "kern36 $name" "${line#R:$name:}"; fi
done <"$O/pgrep-results.txt"
want=$(grep -cE '^send (.*; )?t [A-Za-z0-9-]+ "' "$O/pgrep-root.txt")
[ "$nres" = "$want" ] && ok "kern36 root session: all $want checks reported" || bad "kern36 root session reported $nres of $want checks"
# kernel messages
tr -d '\r' <"$O/pgrep-root-session.log" | grep -a -E 'killed by SIG|panic|out of memory' | grep -av 'dmesg | grep' | grep -av "R:" | head -5 >"$O/pgrep-hits.txt"
[ ! -s "$O/pgrep-hits.txt" ] && ok "kern36 root session: no 'killed by SIG', panic or out of memory" || bad "kern36 root session log has kernel complaints" "$(head -3 "$O/pgrep-hits.txt")"

# ---- a boot as the real user "student"
cat >"$O/pgrep-student.txt" <<EOS
send $HELP
send sleep 900 & A=\$!
send sleep 1
send t s-find "\$(pgrep -x sleep)" "\$A"
send t s-user "\$(pgrep -u student -x sleep)" "\$A"
send t s-user-root-sleep "\$(pgrep -u root -x sleep; echo rc\$?)" "rc1"
send t s-root-process "\$(pgrep -u root -c -x login)" "3"
send t s-kill-root "\$(pkill -x login 2>/dev/null; echo rc\$?)" "rc3"
send pkill -x login
send t s-root-still "\$(pgrep -c -x login)" "3"
send t s-kill-own "\$(pkill -x sleep; echo rc\$?)" "rc0"
send wait
send t s-own-gone "\$(pgrep -c -x sleep)" "0"
send t s-keeps-going "\$(pkill -c login 2>&1 | grep -c 'Operation not permitted')" "3"
send t s-both-alive "\$(pgrep -c login)" "3"
send echo DONE\$((20+2))
expect DONE22
quit
EOS
K36_LOGIN=student:student timeout 200 python3 "$TOP/user/tools/k36serial.py" "$O" "$O/pgrep-student.txt" >"$O/pgrep-student.out" 2>&1
cp "$O/serial-session.log" "$O/pgrep-student-session.log"
tr -d '\r' <"$O/pgrep-student-session.log" | grep -aoE 'R:[A-Za-z0-9_-]+:(PASS|FAIL.*)' >"$O/pgrep-sresults.txt"
nres=0
while IFS= read -r line; do
    name=${line#R:}; name=${name%%:*}
    nres=$((nres+1))
    if [[ $line == *:PASS ]]; then ok "kern36 student login $name"; else bad "kern36 student login $name" "${line#R:$name:}"; fi
done <"$O/pgrep-sresults.txt"
want=$(grep -c '^send t ' "$O/pgrep-student.txt")
[ "$nres" = "$want" ] && ok "kern36 student session: all $want checks reported" || bad "kern36 student session reported $nres of $want checks"
tr -d '\r' <"$O/pgrep-student-session.log" | grep -a -E 'killed by SIG|panic|out of memory' | grep -av 'R:' | head -3 >"$O/pgrep-hits2.txt"
[ ! -s "$O/pgrep-hits2.txt" ] && ok "kern36 student session: no crashes in the log" || bad "kern36 student session log" "$(head -2 "$O/pgrep-hits2.txt")"

echo "total: $PASS passed, $FAIL failed"
[ "$FAIL" = 0 ]
