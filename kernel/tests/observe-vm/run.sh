#!/bin/sh
# Virtual memory made visible: pagewatch, memwatch, mallocwatch and the VM trace events.
#   kernel/tests/observe-vm/run.sh [BUILD_DIR]     (default /tmp/k36-vm; about 6 minutes)
# 1. host: the unit test of the decoder (user/lib/tracefmt_vm.c), and mallocwatch with the
#    allocator demos run natively (kern36 programs run on the Linux build host);
# 2. builds the kernel, the userland, the demos (user/demo/vm-*.c, alloc-*.c) and vt_off,
#    and tr_bench (kernel/tests/trace), stages them in /vtest and /ttest;
# 3. in kern36 (run_vm_tests.py): every demo under pagewatch produces the expected kinds and
#    counts of events, COW copies exactly the written pages, each segfault has its reason,
#    -w, -m, -a, -p, system-wide, the permission rules, tracing off records nothing,
#    memwatch, mallocwatch;
# 4. the overhead check: a boot with QEMU -icount shift=0, getpid must cost exactly
#    VM_ICOUNT instructions with tracing off (default 326: 313 before the thread system calls
#    lengthened the system call table's binary search by one step, docs/observe-vm.md "Cost");
#    VM_ICOUNT=skip skips it;
# 5. fsck of the image.
# Prints PASS/FAIL lines and a summary; exit status 0 only if everything passed.
set -e
O=${1:-/tmp/k36-vm}
case "$O" in /*) ;; *) O="$(pwd)/$O" ;; esac
cd "$(dirname "$0")/../../.."
st=0
echo "== host unit test of the decoder"
make -s -C kernel/tests/observe-vm/host O="$O/vm-host" || st=1
make -s O="$O" -j2 >/dev/null
make -s -C kernel/tests/observe-vm O="$O" TESTROOT="$O/vm-testroot" >/dev/null
make -s -C kernel/tests/trace TESTROOT="$O/vm-testroot" >/dev/null
echo "== host: mallocwatch with the allocator demos"
mw="$O/user-root/bin/mallocwatch"
if [ "$(uname -s)-$(uname -m)" = Linux-x86_64 ]; then
    out=$("$mw" "$O/vm-testroot/vtest/alloc-coalesce") || st=1
    if echo "$out" | grep -q 'merged with the free blocks on BOTH sides' &&
       echo "$out" | grep -q 'merged with the free block AFTER it'; then
        echo "PASS host mallocwatch alloc-coalesce"
    else echo "FAIL host mallocwatch alloc-coalesce"; echo "$out" | tail -20; st=1; fi
    out=$("$mw" "$O/vm-testroot/vtest/alloc-fragmentation") || st=1
    if echo "$out" | grep -q 'fragmentation 40%' && echo "$out" | grep -q 'sbrk grew it'; then
        echo "PASS host mallocwatch alloc-fragmentation"
    else echo "FAIL host mallocwatch alloc-fragmentation"; echo "$out" | tail -20; st=1; fi
    out=$(MALLOC_TRACE=1 "$O/vm-testroot/vtest/alloc-coalesce" | grep -c '^end$') || true
    if [ "$out" = 6 ]; then echo "PASS host MALLOC_TRACE=1: 6 records"; else echo "FAIL host MALLOC_TRACE: $out records"; st=1; fi
    out=$("$O/vm-testroot/vtest/alloc-coalesce")
    case "$out" in "alloc-coalesce: A="*) echo "PASS host: no MALLOC_TRACE, no records" ;;
                   *) echo "FAIL host: output without MALLOC_TRACE: $out"; st=1 ;; esac
else
    echo "SKIP host mallocwatch tests (not an x86_64 Linux host)"
fi
make -s fsimage O="$O" ROOTFS_EXTRA="$O/vm-testroot" >/dev/null
echo "== in kern36"
PYTHONDONTWRITEBYTECODE=1 python3 kernel/tests/observe-vm/run_vm_tests.py "$O" || st=1
if [ "${VM_ICOUNT:-326}" != skip ]; then
    echo "== overhead: getpid instructions with tracing off"
    PYTHONDONTWRITEBYTECODE=1 python3 kernel/tests/observe-vm/run_vm_tests.py "$O" icount "${VM_ICOUNT:-326}" || st=1
fi
echo "== fsck after the run"
"$O/host/fsck.k36fs" "$O/k36fs.img" || st=1
[ $st = 0 ] && echo "ALL VM TESTS PASSED" || echo "SOME VM TESTS FAILED"
exit $st
