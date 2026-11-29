#!/bin/sh
# gen_expected.sh - (re)create the .expected files of the compiler test suite with gcc
# (user/tools/k36-cc: gcc with kern36's headers and libk36c), on the Linux host.
# Run after adding tests:  sh user/tests/cc/gen_expected.sh
HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/../../.." && pwd)
K=$REPO/user/tools/k36-cc
W=$(mktemp -d)
n=0
for f in $HERE/t/*.c $HERE/tt/*.c; do
    if ! $K -w -O0 -o $W/prog "$f" 2> $W/err; then echo "gcc cannot compile $f"; cat $W/err; continue; fi
    (cd $W && ./prog > out 2>&1; echo "[exit $?]" >> out)
    cp $W/out "${f%.c}.expected"
    n=$((n + 1))
done
$K -w -O0 -I$HERE/abi -o $W/abi $HERE/abi/abi_caller.c $HERE/abi/abi_callee.c &&
    (cd $W && ./abi > out 2>&1; echo "[exit $?]" >> out) && cp $W/out $HERE/abi/abi.expected
rm -rf $W
echo "$n expected outputs written"
