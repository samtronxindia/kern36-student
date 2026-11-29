#!/bin/sh
# Host test of the EC protocol (kernel/acpi/ec_proto.c) against a simulated EC.
#   kernel/tests/acpi/run_ec_test.sh [OUT_DIR]      (default /tmp/k36-ec-test)
set -e
here=$(cd "$(dirname "$0")" && pwd)
out=${1:-/tmp/k36-ec-test}
mkdir -p "$out"
gcc -std=gnu11 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
    -o "$out/ec_test" "$here/ec_test.c" "$here/../../acpi/ec_proto.c" "$here/../../acpi/ec_sim.c"
"$out/ec_test"
