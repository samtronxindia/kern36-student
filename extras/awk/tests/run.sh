#!/bin/sh
# run.sh [O_DIR] - test the awk package: build, host checks, then inside kern36 (QEMU).
#
# Builds kern36 and the extras repository into O_DIR (default: build/ at the top of the
# tree), runs tests/cases.sh with the built awk on this machine (also against the host's
# own awk where one exists), then boots kern36 with the repository on its disk, installs
# the package with "pkg install awk" and runs the same cases.sh there, plus pipelines in
# the interactive shell. One PASS/FAIL line per check, a total, exit 1 if anything failed.
set -u
T=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$T/../../.." && pwd)
O=${1:-$TOP/build}
mkdir -p "$O" && O=$(cd "$O" && pwd)
PROG=$O/extras/awk/prog
UP=$TOP/third_party/onetrue-awk
LOG=$O/awk-tests.log
: > "$LOG"
pass=0
fail=0
ok() { pass=$((pass + 1)); echo "PASS $1"; }
bad() { fail=$((fail + 1)); echo "FAIL $1"; }
result() { if [ "$2" -eq 0 ]; then ok "$1"; else bad "$1"; fi; }

# ---- build ---------------------------------------------------------------------------
cd "$TOP" || exit 1
echo "building into $O (log: $LOG)"
make -j2 O="$O" >> "$LOG" 2>&1 && make fsimage KEEP_PKGS=0 O="$O" >> "$LOG" 2>&1 &&
    make extras O="$O" >> "$LOG" 2>&1
result "build: kern36, image and extras repository" $?
if [ ! -x "$PROG" ]; then
    bad "build: $PROG exists"
    echo "total: $pass passed, $fail failed"
    exit 1
fi

# Our own code (compat.c) must be warning-free under the default flags.
gcc -std=gnu11 -O2 -Wall -Wextra -Werror -ffreestanding -nostdinc -isystem "$TOP/user/include" \
    -fno-stack-protector -fno-pie -DK36_LIBC -I "$TOP/extras/awk/include" \
    -include "$TOP/extras/awk/compat.h" -c "$TOP/extras/awk/compat.c" -o "$O/extras/awk/compat-check.o" \
    >> "$LOG" 2>&1
result "build: compat.c has no warnings under -Wall -Wextra -Werror" $?

# The committed proctab.c must be what maketab makes from the committed awkgram.tab.h.
G=$O/extras/awk/gen-check
rm -rf "$G" && mkdir -p "$G" && cp "$UP/maketab.c" "$UP/awk.h" "$UP/proto.h" "$UP/awkgram.tab.h" "$G/" &&
    gcc -o "$G/maketab" "$G/maketab.c" >> "$LOG" 2>&1 && (cd "$G" && ./maketab awkgram.tab.h > proctab.c) &&
    cmp -s "$G/proctab.c" "$UP/proctab.c"
result "build: committed proctab.c matches maketab output for awkgram.tab.h" $?
rm -rf "$G"

ls "$O"/extras-repo/awk_*_x86_64.k36pkg > /dev/null 2>&1
result "build: package awk in $O/extras-repo" $?

# ---- host ----------------------------------------------------------------------------
"$PROG" --version | grep -q '^awk version 20261106$'
result "host: --version" $?
REF=
for a in awk mawk gawk; do
    p=$(command -v "$a" 2>/dev/null) || continue
    REF=$p
    break
done
[ -n "$REF" ] && echo "host awk for comparison: $REF"
sh "$T/cases.sh" "$PROG" $REF > "$O/awk-host-cases.txt" 2>&1
st=$?
sed -n 's/^\(PASS\|FAIL\) /\1 host: /p' "$O/awk-host-cases.txt"
pass=$((pass + $(grep -c '^PASS ' "$O/awk-host-cases.txt")))
fail=$((fail + $(grep -c '^FAIL ' "$O/awk-host-cases.txt")))
if [ $st -ne 0 ]; then grep -v '^PASS ' "$O/awk-host-cases.txt"; fi
ncases=$(grep -c '^check ' "$T/cases.sh")

# ---- kern36 --------------------------------------------------------------------------
S=$O/awk-stage
rm -rf "$S" && mkdir -p "$S/opt/awkrepo" "$S/opt/awktest"
cp "$O"/extras-repo/INDEX "$O"/extras-repo/INDEX.sig "$O"/extras-repo/kern36-extras.pub \
   "$O"/extras-repo/*.k36pkg "$S/opt/awkrepo/"
cp "$T/cases.sh" "$S/opt/awktest/"
make fsimage KEEP_PKGS=0 O="$O" ROOTFS_EXTRA="$S" >> "$LOG" 2>&1
result "kern36: image with the repository in /opt/awkrepo" $?

SCRIPT=$O/awk-k36.script
# Every marker is split in the typed text (echo "K1""-$?", print "K8" "-" s), so an expect
# only ever matches the program's output, never the console's echo of the command.
cat > "$SCRIPT" <<'EOF'
send echo "K0""-$(whoami)"
expect K0-\w
send sudo pkg add-repo file:///opt/awkrepo /opt/awkrepo/kern36-extras.pub > /dev/null; echo "K1""-$?"
expect [Pp]assword|K1-\d
send student
expect K1-\d
send sudo pkg update > /dev/null 2>&1; sudo pkg install -y awk > /dev/null 2>&1; echo "K2""-$?"
expect K2-\d
send echo "K3""-$(command -v awk)-$(awk --version)"
expect K3-/
send test -f /usr/share/man/man1/awk.1 && test -f /usr/share/doc/awk/LICENSE; echo "K4""-$?"
expect K4-\d
send echo "K5""-$(man awk 2>&1 | head -1 | tr -s ' ')"
expect K5-\w
send pkg verify awk > /dev/null 2>&1; echo "K6""-$?"
expect K6-\d
send echo "K7""-$(ps | awk '{ print $1 }' | head -1)"
expect K7-\w
send ls -l /bin | awk '$1 ~ /^-/ { s += $5 } END { print "K8" "-" s }'; cat /bin/* 2>/dev/null | wc -c | awk '{ print "K9" "-" $1 }'
expect K9-\d
send seq 1 100000 | awk '{ s += $1 } END { print "K10" "-" NR "-" s }'
expect K10-\d
send awk 'BEGIN { while (("ls /opt/awkrepo" | getline f) > 0) n++; print "K11" "-" n; system("echo K12""-from-system"); print "K13" "-b" | "sort"; print "K13" "-a" | "sort"; close("sort"); print "K13" "-end" }'
expect K13-end
send awk 'BEGIN { print 1' ; echo "K14""-$?"
expect K14-\d
send awk '{ print }' /no/such/file; echo "K15""-$?"
expect K15-\d
send cd /tmp && sh /opt/awktest/cases.sh /usr/bin/awk; echo "K16""-$?"
expect PASS fields-default
expect PASS str-case
expect PASS re-not-match
expect PASS large-sum
expect PASS large-gsub
expect K16-\d
send sudo pkg remove -y awk > /dev/null 2>&1; test -e /usr/bin/awk; echo "K17""-$?"
expect K17-\d
quit
EOF
echo "booting kern36 (log: $O/serial-session.log)"
K36_LOGIN=student:student timeout 1500 python3 "$TOP/user/tools/k36serial.py" "$O" "$SCRIPT" >> "$LOG" 2>&1
result "kern36: session completed (every expect matched)" $?
pkill -f "qemu-system-x86_64.*$O/disk.img" 2>/dev/null

# The guest's output without carriage returns and colour codes.
CLEAN=$O/awk-k36-clean.log
tr -d '\r' < "$O/serial-session.log" | sed 's/\x1b\[[0-9;]*[A-Za-z]//g' > "$CLEAN"
k() { grep -q -- "$2" "$CLEAN"; result "kern36: $1" $?; }
nrepo=$(ls "$S/opt/awkrepo" | wc -l | tr -d ' ')
k "logged in as the unprivileged user student" 'K0-student$'
k "sudo pkg add-repo file:///opt/awkrepo" 'K1-0$'
k "sudo pkg install awk" 'K2-0$'
k "/usr/bin/awk is installed and runs" 'K3-/usr/bin/awk-awk version 20261106$'
k "manual page and LICENSE installed" 'K4-0$'
k "man awk shows the page" 'K5-AWK(1) kern36 manual AWK(1)$'
k "pkg verify awk" 'K6-0$'
k "ps | awk '{print \$1}' prints the PID column" 'K7-PID$'
s8=$(sed -n 's/.*K8-\([0-9]*\)$/\1/p' "$CLEAN" | head -1)
s9=$(sed -n 's/.*K9-\([0-9]*\)$/\1/p' "$CLEAN" | head -1)
[ -n "$s8" ] && [ "$s8" = "$s9" ]
result "kern36: ls -l /bin | awk '{s+=\$5} END{print s}' equals cat /bin/* | wc -c ($s8)" $?
k "seq 1 100000 | awk sum (100,000 lines)" 'K10-100000-5000050000$'
k "\"cmd\" | getline in the interactive shell" "K11-$nrepo\$"
k "system() through /bin/sh" 'K12-from-system$'
grep -A2 'K13-a$' "$CLEAN" | tr '\n' ' ' | grep -q 'K13-a K13-b K13-end $'
result "kern36: print | \"sort\" and close()" $?
k "syntax error: exit status 2" 'K14-2$'
k "missing file: exit status 2" 'K15-2$'
k "missing file: error message" "awk: can't open file /no/such/file"
k "cases.sh finished with status 0" 'K16-0$'
k "sudo pkg remove awk removes /usr/bin/awk" 'K17-1$'
grep -E '^(PASS|FAIL) ' "$CLEAN" | sed 's/^\(PASS\|FAIL\) /\1 kern36: /'
kp=$(grep -c '^PASS ' "$CLEAN")
kf=$(grep -c '^FAIL ' "$CLEAN")
pass=$((pass + kp))
fail=$((fail + kf))
[ "$kp" -eq "$ncases" ] && grep -q "^cases: $ncases passed, 0 failed$" "$CLEAN"
result "kern36: all $ncases cases ran and passed ($kp PASS lines)" $?
if grep -nE 'killed by SIG|panic|out of memory' "$CLEAN"; then
    bad "kern36: no 'killed by SIG', 'panic' or 'out of memory' in the serial log"
else
    ok "kern36: no 'killed by SIG', 'panic' or 'out of memory' in the serial log"
fi
if [ "$fail" -ne 0 ]; then
    grep -B2 -A12 '^FAIL ' "$CLEAN" | head -80
fi

echo "total: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
