#!/bin/sh
# fuzz.sh FIRST LAST [JOBS] - differential testing against gcc (host only).
# For each seed: gen.py SEED > prog.c; build it with gcc (user/tools/k36-cc, -O0 and -O2)
# and with our cc; run all three; any difference in output or exit status is reported and
# the program is kept as $FUZZ_DIR/fail-SEED.c. A program on which gcc -O0 and -O2
# disagree would have undefined behaviour (a generator bug): it is reported and skipped.
# Environment: KCC (our cc, default $KCC_SYSROOT/bin/cc), KCC_SYSROOT, K36_BUILD (for
# k36-cc), FUZZ_DIR (default /tmp/kcc-fuzz).
HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/../../../.." && pwd)
FUZZ_DIR=${FUZZ_DIR:-/tmp/kcc-fuzz}
KCC=${KCC:-$KCC_SYSROOT/bin/cc}
export KCC KCC_SYSROOT K36_BUILD FUZZ_DIR

if [ "$1" = --one ]; then
    s=$2 d=$FUZZ_DIR/w$2
    mkdir -p $d
    python3 "$HERE/gen.py" $s > $d/p.c
    if ! "$REPO/user/tools/k36-cc" -w -O0 -o $d/g0 $d/p.c 2> $d/gerr; then
        echo "seed $s: gcc rejects"; cp $d/p.c "$FUZZ_DIR/gccfail-$s.c"; rm -rf $d; exit 0
    fi
    "$REPO/user/tools/k36-cc" -w -O2 -o $d/g2 $d/p.c 2> /dev/null
    if ! "$KCC" -w -o $d/k $d/p.c 2> $d/kerr; then
        echo "seed $s: CC FAILED TO COMPILE"; cp $d/p.c "$FUZZ_DIR/fail-$s.c"; head -3 $d/kerr; rm -rf $d; exit 0
    fi
    (cd $d && { timeout 10 ./g0 > o0 2>&1; echo "exit $?" >> o0; timeout 10 ./g2 > o2 2>&1; echo "exit $?" >> o2
                timeout 10 ./k > ok 2>&1; echo "exit $?" >> ok; })
    if ! cmp -s $d/o0 $d/o2; then
        echo "seed $s: gcc -O0 and -O2 disagree (undefined behaviour?), skipped"; cp $d/p.c "$FUZZ_DIR/ub-$s.c"
    elif cmp -s $d/o0 $d/ok; then
        echo "seed $s: ok"
    else
        echo "seed $s: MISMATCH"; cp $d/p.c "$FUZZ_DIR/fail-$s.c"; diff $d/o0 $d/ok | head -4
    fi
    rm -rf $d
    exit 0
fi

FIRST=${1:-1} LAST=${2:-100} JOBS=${3:-2}
mkdir -p "$FUZZ_DIR"
seq $FIRST $LAST | xargs -P $JOBS -n 1 sh "$0" --one > "$FUZZ_DIR/log.$FIRST-$LAST"
ok=$(grep -c ': ok$' "$FUZZ_DIR/log.$FIRST-$LAST")
grep -v ': ok$' "$FUZZ_DIR/log.$FIRST-$LAST"
echo "fuzz: seeds $FIRST..$LAST: $ok agree with gcc"
