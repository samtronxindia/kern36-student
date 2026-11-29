#!/bin/sh
# Build the network test programs (user/tests/net/*.c) with libk36c, like user/Makefile
# builds the utilities.   build_tests.sh BUILD_DIR OUT_DIR
set -e
O=$(cd "$1" && pwd)
OUT=$2
TOP=$(cd "$(dirname "$0")/../../.." && pwd)
# These programs run inside kern36: use the same compiler prefix as the Makefiles (CROSS).
if [ -z "${CROSS+set}" ]; then
    case $(uname -s)-$(uname -m) in Darwin-*) CROSS="x86_64-elf-" ;; *-x86_64) CROSS="" ;; *) CROSS="x86_64-linux-gnu-" ;; esac
fi
export CROSS
make -s -C "$TOP/user" O="$O" >/dev/null
mkdir -p "$OUT"
CFLAGS="-std=gnu11 -O2 -g -Wall -Wextra -ffreestanding -nostdinc -isystem $TOP/user/include -fno-stack-protector -fno-pie -fno-pic -fno-omit-frame-pointer -DK36_LIBC"
LDFLAGS="-nostdlib -static -no-pie -Wl,-Ttext-segment=0x400000 -Wl,-z,noexecstack -Wl,--build-id=none"
for f in "$TOP"/user/tests/net/*.c; do
    n=$(basename "$f" .c)
    ${CROSS}gcc $CFLAGS $LDFLAGS -o "$OUT/$n" "$O/user/crt/crt0.o" "$f" "$O/user/libk36c.a"
done
