#!/bin/sh
# run_all.sh - the userland test suites inside kern36 (staged in /tests by "make tests-root").
# Prints one PASS/FAIL line per suite and a final summary line, also to /tmp/results.txt.
cd /tests || exit 2
TMPDIR=/tmp
export TMPDIR
results=/tmp/results.txt
: > $results
suite() {
    name=$1
    shift
    echo "=== $name"
    if "$@" > /tmp/$name.log 2>&1; then
        echo "PASS $name" | tee -a $results
    else
        echo "FAIL $name (exit $?)" | tee -a $results
        tail -n 15 /tmp/$name.log
    fi
    tail -n 1 /tmp/$name.log
}
suite libc ./libc_test /tests/data
suite libc-nofpu ./libc_test_nofpu
suite shell /bin/sh ./run_sh_tests.sh /bin/sh /tests/sh
suite utils ./run_util_tests.sh /
suite procs /bin/sh ./stress.sh
echo "=== summary"
cat $results
grep -c PASS $results | { read n; echo "kern36 userland tests: $n of 5 suites passed"; }
