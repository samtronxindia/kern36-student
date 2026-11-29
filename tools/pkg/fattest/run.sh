#!/bin/sh
# tools/pkg/fattest/run.sh O - build and run the FAT32 driver's host tests (ASan + UBSan):
# random operations with 512-byte and 4 KiB clusters checked with fsck.fat and mtools, and
# the rename-over crash test. Needs mtools and dosfstools.
set -u
O=${1:?usage: run.sh BUILD_DIR}
T=$O/fattest
mkdir -p $T
HERE=$(cd "$(dirname "$0")" && pwd)
K=$HERE/../../../kernel/fs/fat
gcc -std=gnu11 -O1 -g -Wall -Wextra -fsanitize=address,undefined -fno-sanitize-recover=all \
    -I$K -o $T/test_fat $HERE/test_fat.c $K/fat_core.c || exit 2
command -v mformat >/dev/null && command -v fsck.fat >/dev/null || { echo "SKIP: FAT tests need mtools and dosfstools"; exit 0; }
F=0
mkimg() { rm -f $1; truncate -s ${2}M $1; mformat -i $1 -F -c $3 -v K36BOOT :: >/dev/null 2>&1 || { echo "mformat failed"; exit 2; }; }
for spc in 1 8; do
    for seed in 1 2 3 4 5; do
        mkimg $T/img 64 $spc
        $T/test_fat random $T/img $seed 1500 | tail -1 | sed "s/^\(....\):/\1: [cluster $((spc * 512)) B]/" | grep -q '^PASS' && \
            echo "PASS: random FAT test, $((spc * 512))-byte clusters, seed $seed" || {
            echo "FAIL: random FAT test, $((spc * 512))-byte clusters, seed $seed"; $T/test_fat random $T/img $seed 1500 | grep -v '^PASS' | head; F=$((F + 1)); }
    done
done
# a small volume (4 MiB, 8034 clusters: legal for mformat, too few for the FAT32 spec):
# writes run out of space; ENOSPC must leave everything consistent
mkimg $T/img 4 1
$T/test_fat random $T/img 99 3000 > $T/full.log 2>&1; grep -q "^PASS" $T/full.log && echo "PASS: random FAT test on a small (4 MiB) volume: $(grep -o '[0-9]* out-of-space refusals' $T/full.log)" || {
    # write failures with -ENOSPC show up as FAIL lines about write; anything else is a bug
    echo "FAIL: random FAT test on a small volume"; grep FAIL $T/full.log | head -5; F=$((F + 1)); }
mkimg $T/img 64 1
$T/test_fat crash $T/img > $T/crash.log 2>&1 || F=$((F + 1))
grep -v "^PASS: rename" $T/crash.log | sed 's/^/  /'; grep -q "^PASS" $T/crash.log && echo "PASS: rename-over crash test" || echo "FAIL: rename-over crash test" 
rm -f $T/img $T/img.*
echo "fattest: $F failure(s)"
[ $F = 0 ]
