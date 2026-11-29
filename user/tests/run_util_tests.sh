#!/bin/sh
# run_util_tests.sh ROOT - run the utility tests (tests/util/*.sh, expected output made with
# GNU coreutils) with the programs in ROOT/bin first on PATH, using ROOT/bin/sh.
# Inside kern36: /tests/run_util_tests.sh /
ROOT=${1:-/}
HERE=$(cd "$(dirname "$0")" && pwd)
PATH=$ROOT/bin:$ROOT/sbin:$PATH
export PATH
SUITE=utility
export SUITE
exec "$ROOT/bin/sh" "$HERE/run_sh_tests.sh" "$ROOT/bin/sh" "$HERE/util"
