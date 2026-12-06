#!/usr/bin/env python3
"""bench.py - the cost of the iosync hooks when tracing is off: guest instructions per getpid.

    python3 kernel/tests/observe-iosync/bench.py O_DIR [BASELINE_O_DIR]

Boots O_DIR under QEMU with -icount shift=0 (one guest nanosecond per instruction, so
the time of a getpid() round trip is its instruction count) and runs /ios/ios_bench. The
number must equal the one measured on the kernel without the hooks (309 on main a0c9026;
docs/tracing.md says 313 for an older tree). With BASELINE_O_DIR (a build of the tree before the change, with the same
ROOTFS_EXTRA) it boots both and compares them. Exit status 0 if equal."""
import os, re, subprocess, sys, time
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', '..', '..', 'user', 'tools'))
import k36serial   # noqa: E402

PROMPT = r'[$#] $'
# 309 measured on main a0c9026 (docs/tracing.md says 313 for an older tree) and on e917192.
# 322 since the threads change added clone, futex, sched_getaffinity and set_robust_list to
# the system call table: the binary search for getpid (kernel/syscall/table.c) takes 8
# steps instead of 7 (13 instructions). The same tree without those four entries measures
# 310 (309 + the rounding of the timer interrupt's share): the hooks themselves cost nothing.
REFERENCE = 322


def measure(odir):
    real_popen = subprocess.Popen

    def popen(cmd, **kw):                      # same QEMU command line plus -icount
        if cmd and str(cmd[0]).startswith('qemu-system'):
            cmd = list(cmd) + ['-icount', 'shift=0']
        return real_popen(cmd, **kw)
    subprocess.Popen = popen
    try:
        g = k36serial.Guest(odir)
    finally:
        subprocess.Popen = real_popen
    try:
        if not g.expect(r'login: $', 600):
            return None
        g.send('root'); g.expect(r'Password: ', 60); g.send('root')
        if not g.expect(PROMPT, 120):
            return None
        start = len(g.text())
        g.send('/ios/ios_bench 20000')
        g.expect(PROMPT, 900)
        m = re.search(r'IOSBENCH getpid n=\d+ per_call_ns=(\d+)', g.text()[start:])
        return int(m.group(1)) if m else None
    finally:
        g.quit()


def main():
    odir = sys.argv[1]
    new = measure(odir)
    print('getpid instruction count (tracing off, iosync hooks): %s' % new)
    base = None
    if len(sys.argv) > 2:
        base = measure(sys.argv[2])
        print('getpid instruction count (tree before the change): %s' % base)
    ref = base if base is not None else REFERENCE
    ok = new is not None and new == ref
    print(('PASS' if ok else 'FAIL') + ' getpid costs the same instruction count as before (%s vs %s)' % (new, ref))
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
