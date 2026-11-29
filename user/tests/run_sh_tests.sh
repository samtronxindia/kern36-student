#!/bin/sh
# run_sh_tests.sh SHELL DIR - run every DIR/*.sh with SHELL in a fresh scratch directory and
# compare its output (stdout and stderr, then "[exit N]") with DIR/*.out.
# Prints FAIL lines and a summary; exit status 0 if everything passed. VERBOSE=1 shows diffs.
# Runs on the Linux host (make test-sh) and inside kern36 (/tests/run_sh_tests.sh).
SH=$1
DIR=$2
if [ -z "$SH" ] || [ -z "$DIR" ]; then echo "usage: run_sh_tests.sh SHELL DIR" >&2; exit 2; fi
case $DIR in /*) ;; *) DIR=$PWD/$DIR ;; esac
case $SH in /*) ;; */*) SH=$PWD/$SH ;; esac
TMP=${TMPDIR:-/tmp}/shtests.$$
pass=0
fail=0
for t in "$DIR"/*.sh; do
    name=${t##*/}
    name=${name%.sh}
    rm -rf "$TMP"
    mkdir -p "$TMP" || exit 2
    ( cd "$TMP" && "$SH" "$t" > "$TMP.out" 2>&1; echo "[exit $?]" >> "$TMP.out" ) < /dev/null
    if cmp -s "$TMP.out" "${t%.sh}.out"; then
        pass=$((pass + 1))
    else
        fail=$((fail + 1))
        echo "FAIL $name"
        if [ -n "$VERBOSE" ]; then
            echo "--- expected"; cat "${t%.sh}.out"; echo "--- got"; cat "$TMP.out"; echo "---"
        fi
    fi
done
rm -rf "$TMP" "$TMP.out"
echo "${SUITE:-shell} tests: $pass passed, $fail failed"
[ $fail -eq 0 ]
