#!/bin/sh
# run.sh [ROOT] - the compiler test suite. Runs on the Linux host and inside kern36.
#
#   t/*.c, tt/*.c   programs: compiled with $ROOT/bin/cc, run, and their output (plus the
#                   exit status) compared with NAME.expected, which was produced by gcc
#                   (gen_expected.sh). tt/ holds the generated torture tests.
#   e/*.c           bad programs: NAME.expect gives the expected exit status of cc (rc=0
#                   warnings only, rc=1 errors) and lines that must appear in its messages.
#   abi/            caller and callee in separate files (with gcc they are also mixed,
#                   see abi.sh on the host).
#
# ROOT is the system root that holds bin/cc and usr/include, usr/lib (default /, i.e. the
# running kern36). Options through the environment: TESTS="t e" (which groups),
# QUICK=1 (only every 4th generated torture test), KEEP=1 (keep the work directory).
ROOT=${1:-/}
HERE=$(cd "$(dirname "$0")" && pwd)
CC=${CC:-$ROOT/bin/cc}
case $ROOT in /) ;; *) KCC_SYSROOT=$ROOT; export KCC_SYSROOT ;; esac
W=${TMPDIR:-/tmp}/cc-tests.$$
mkdir -p $W || exit 1
pass=0 fail=0 failed=""
TESTS=${TESTS:-"t tt e abi"}

run_prog() {   # $1 = source, $2 = name
    if ! $CC -w -o $W/prog "$1" > $W/cc.out 2>&1; then
        fail=$((fail + 1)); failed="$failed $2"
        echo "FAIL $2: does not compile"; head -5 $W/cc.out
        return
    fi
    (cd $W && ./prog > $W/out 2>&1; echo "[exit $?]" >> $W/out)
    if cmp -s $W/out "${1%.c}.expected"; then
        pass=$((pass + 1))
    else
        fail=$((fail + 1)); failed="$failed $2"
        echo "FAIL $2: wrong output"
        if command -v diff > /dev/null 2>&1; then diff "${1%.c}.expected" $W/out | head -6
        else echo "--- expected:"; head -5 "${1%.c}.expected"; echo "--- got:"; head -5 $W/out; fi
    fi
}

for group in $TESTS; do
    case $group in
    t|tt)
        n=0
        for f in $HERE/$group/*.c; do
            [ -f "${f%.c}.expected" ] || continue
            n=$((n + 1))
            if [ -n "$QUICK" ] && [ $group = tt ] && [ $((n % 4)) != 1 ]; then continue; fi
            run_prog "$f" "$group/$(basename $f .c)"
        done ;;
    e)
        for f in $HERE/e/*.c; do
            name=e/$(basename $f .c)
            $CC -Wall -Wextra -c -o $W/e.o "$f" > $W/msgs 2>&1
            rc=$?
            [ $rc != 0 ] && rc=1
            ok=1
            want=$(head -1 "${f%.c}.expect")
            [ "rc=$rc" = "$want" ] || { ok=0; echo "FAIL $name: cc exit status $rc, expected $want"; }
            tail -n +2 "${f%.c}.expect" > $W/lines
            while IFS= read -r line; do
                grep -F -e "$line" $W/msgs > /dev/null || { ok=0; echo "FAIL $name: missing message: $line"; }
            done < $W/lines
            if [ $ok = 1 ]; then pass=$((pass + 1)); else fail=$((fail + 1)); failed="$failed $name"; sed 's/^/    | /' $W/msgs | head -8; fi
        done ;;
    abi)
        if $CC -w -I$HERE/abi -o $W/abi $HERE/abi/abi_caller.c $HERE/abi/abi_callee.c > $W/cc.out 2>&1 &&
           (cd $W && ./abi > $W/out 2>&1; echo "[exit $?]" >> $W/out) && cmp -s $W/out $HERE/abi/abi.expected; then
            pass=$((pass + 1))
        else
            fail=$((fail + 1)); failed="$failed abi"; echo "FAIL abi"; head -5 $W/cc.out
        fi ;;
    esac
done
[ -z "$KEEP" ] && rm -rf $W
echo "compiler tests: $pass passed, $fail failed"
[ $fail = 0 ] || { echo "failed:$failed"; exit 1; }
exit 0
