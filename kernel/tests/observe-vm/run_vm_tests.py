#!/usr/bin/env python3
"""run_vm_tests.py - the virtual-memory observation tests (pagewatch, memwatch, mallocwatch).

    python3 kernel/tests/observe-vm/run_vm_tests.py O_DIR            the functional tests
    python3 kernel/tests/observe-vm/run_vm_tests.py O_DIR icount N   the overhead check

O_DIR must hold disk.img and a k36fs.img built with ROOTFS_EXTRA=<the test programs>
(kernel/tests/observe-vm/run.sh does all of that): the demos in /vtest, tr_bench in /ttest.
Boots QEMU through user/tools/k36serial.py's Guest class, logs in as root, types commands
over the serial console and prints one PASS/FAIL line per check. Exit status 0 only if
everything passed.

icount N: boots with QEMU -icount shift=0 (the guest clock advances 1 ns per instruction)
and checks that tr_bench's getpid costs exactly N instructions per call with tracing off,
the number measured on the kernel before the VM hooks (docs/observe-vm.md, "Cost")."""
import os, re, subprocess, sys, time
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', '..', '..', 'user', 'tools'))
import k36serial                # noqa: E402
from k36serial import Guest     # noqa: E402

ANSI = re.compile(r'\x1b\[[0-9;?]*[A-Za-z]')
PROMPT = r'[$#] $'
results = []


def strip(s):
    return ANSI.sub('', s).replace('\r', '')


class T:
    def __init__(self, g):
        self.g = g

    def run(self, cmd, timeout=120):
        """Type cmd, wait for the prompt; return (ok, output without the echoed command)."""
        start = len(self.g.text())
        self.g.send(cmd)
        ok = self.g.expect(PROMPT, timeout)
        out = strip(self.g.text()[start:])
        out = out.split('\n', 1)[1] if '\n' in out else ''
        out = re.sub(r'[^\n]*' + PROMPT.replace('$', '') + r'\s*$', '', out)
        if not ok:
            self.g.type('\x03')
            time.sleep(0.5)
            self.g.send('')
            self.g.expect(PROMPT, 10)
        return ok, out

    def file(self, path, timeout=60):
        """The contents of a guest file, between markers (no interleaving with the echo)."""
        ok, out = self.run('echo BEGIN-OF-FILE; cat %s; echo END-OF-FILE' % path, timeout)
        m = re.search(r'^BEGIN-OF-FILE\n(.*?)^END-OF-FILE', out, re.S | re.M)
        return m.group(1) if m else out

    def check(self, name, ok, detail=''):
        results.append(bool(ok))
        print(('PASS ' if ok else 'FAIL ') + name + ('' if ok else '\n    ' + repr(detail[-2000:])), flush=True)
        return ok


def login(g, t):
    ok = g.expect(r'login: $', 120)
    if ok:
        g.send('root')
        ok = g.expect(r'Password: ', 30)
        g.send('root')
        ok = ok and g.expect(PROMPT, 60)
    return t.check('boot and login as root', ok, strip(g.text()))


def faults(out, pid=None):
    """(pid, addr, rest) of every page-fault line."""
    r = []
    for m in re.finditer(r'^\[ *[0-9.]+\] [^(]+\(([0-9]+)\)  #[0-9]+ page fault[^:]*: (read of|write to|execute at) '
                         r'(0x[0-9a-f]+) (.*)$', out, re.M):
        if pid is None or m.group(1) == str(pid):
            r.append((int(m.group(1)), int(m.group(3), 16), m.group(4)))
    return r


def functional(odir):
    g = Guest(odir)
    t = T(g)
    if not login(g, t):
        g.quit()
        return
    t.run('cd /tmp')

    # ---- demand paging: one demand-zero fault per page, new page tables for the first ----
    t.run('pagewatch /vtest/vm-demand-zero 16 > /tmp/dz.txt')
    out = t.file('/tmp/dz.txt')
    f = [x for x in faults(out) if '(mmap rw-)' in x[2]]
    t.check('demand-zero: 16 faults in the mmap region, all demand-zero',
            len(f) == 16 and all('-> demand-zero: new zeroed frame 0x' in x[2] for x in f), out)
    t.check('demand-zero: consecutive pages', [x[1] - f[0][1] for x in f] == [i * 4096 for i in range(16)]
            if len(f) == 16 else False, out)
    t.check('demand-zero: the first fault needs page-table pages, the others none',
            len(f) == 16 and re.search(r'\+[123] page-table pages?$', f[0][2]) and
            not any('page-table' in x[2] for x in f[1:]) and 'new page-table page' in out, out)
    t.check('demand-zero: exec line, regions, mmap line, exit line, summary',
            re.search(r'exec /vtest/vm-demand-zero: new address space, [0-9]+ regions', out) and
            re.search(r'region 1 of [0-9]+: 0x400000-', out) and
            re.search(r'mmap\(64 KiB, PROT_READ\|PROT_WRITE, MAP_PRIVATE\) = 0x[0-9a-f]+: new mmap region .*16 pages, '
                      r'none present yet', out) and
            re.search(r'exit: address space freed: [0-9]+ frames back to the free pool', out) and
            re.search(r'^pagewatch: [0-9]+ faults \([0-9]+ demand-zero', out, re.M), out)

    # ---- -w: the translation, level by level, of the frame just mapped ----
    t.run('pagewatch -w /vtest/vm-demand-zero 3 > /tmp/dzw.txt')
    out = t.file('/tmp/dzw.txt')
    frames = re.findall(r'\(mmap rw-\) -> demand-zero: new zeroed frame (0x[0-9a-f]+)', out)
    walks = re.findall(r'=> 4 KiB page at frame (0x[0-9a-f]+) \+ offset 0x0 = physical', out)
    t.check('-w: one walk per fault, ending at the frame the fault mapped', len(frames) == 3 and
            frames == walks[-3:], out)
    t.check('-w: four levels with indexes and entries',
            len(re.findall(r'^  level [4321] (PML4|PDPT|PD  |PT  ) table at phys 0x[0-9a-f]+ +entry \[ *[0-9]+\] = '
                           r'0x[0-9a-f]{16}  P W U', out, re.M)) >= 12 and
            re.search(r'^  split: PML4 index [0-9]+, PDPT index [0-9]+, PD index [0-9]+, PT index [0-9]+, offset '
                      r'0x000$', out, re.M), out)

    # ---- -m: the map ----
    t.run('pagewatch -m /vtest/vm-demand-zero 16 > /tmp/dzm.txt')
    out = t.file('/tmp/dzm.txt')
    t.check('-m: the map at exit: the mmap region full, code present',
            re.search(r'^address space of vm-demand-zero\([0-9]+\):$', out, re.M) and
            re.search(r'^  [0-9a-f]{12}-[0-9a-f]{12} mmap   rw- +64 KiB \[#{16}\] 16/16$', out, re.M) and
            re.search(r'^  000000401000-[0-9a-f]{12} code   r-x .*\[#+\] ([0-9]+)/\1$', out, re.M), out)

    # ---- copy-on-write: the child copies exactly the pages it writes ----
    for pages, writes in ((8, 3), (16, 6)):
        t.run('pagewatch /vtest/vm-cow %d %d > /tmp/cow.txt' % (pages, writes))
        out = t.file('/tmp/cow.txt')
        m = re.search(r'array of [0-9]+ pages at 0x([0-9a-f]+)-0x([0-9a-f]+)', out)
        fk = re.search(r'\(([0-9]+)\)  fork -> child ([0-9]+): ([0-9]+) pages now shared copy-on-write', out)
        if not (m and fk):
            t.check('cow %d/%d: fork line and array' % (pages, writes), False, out)
            continue
        lo, hi = int(m.group(1), 16), int(m.group(2), 16)
        parent, child = int(fk.group(1)), int(fk.group(2))
        half = (pages + 1) // 2
        want = sorted(lo + (2 * i if i < half else 2 * (i - half) + 1) * 4096 for i in range(writes))
        cf = [x for x in faults(out, child) if lo <= x[1] < hi]
        copies = sorted(x[1] for x in cf if '-> copy-on-write: frame 0x' in x[2] and '(shared by 2) copied' in x[2])
        t.check('cow %d/%d: the child copies exactly the %d pages it writes' % (pages, writes, writes),
                copies == want and len(cf) == writes, out)
        t.check('cow %d/%d: fork shares at least the array' % (pages, writes), int(fk.group(3)) >= pages and
                re.search(r'parent\'s TLB flushed \(CR3 reloaded\)', out), out)
        pf = [x for x in faults(out, parent) if x[1] == lo]
        t.check('cow %d/%d: afterwards the parent reuses its page without a copy' % (pages, writes),
                pf and 'nobody else uses frame' in pf[-1][2] and 'made writable, no copy' in pf[-1][2], out)
        t.check('cow %d/%d: the child frees only its copies' % (pages, writes), re.search(
            r'\(%d\)  exit: address space freed: [0-9]+ frames? back to the free pool, [0-9]+ still used by another '
            r'process' % child, out), out)

    # ---- segmentation faults, each with its reason ----
    t.run('pagewatch /vtest/vm-segfault > /tmp/segv.txt')
    out = t.file('/tmp/segv.txt')
    t.check('segfault: NULL pointer, not mapped', re.search(
        r'read of 0x0 \(no region: the first 64 KiB are never mapped, a NULL pointer\) -> SIGSEGV \(address not '
        r'mapped\)', out), out)
    t.check('segfault: write to code, protection', re.search(
        r'write to 0x4[0-9a-f]+ \(code r-x\) -> SIGSEGV \(the region is not writable\)', out), out)
    t.check('segfault: beyond the heap, not mapped, with the gap', re.search(
        r'write to 0x[0-9a-f]+ \(no region: nothing mapped from 0x[0-9a-f]+ to 0x[0-9a-f]+\) -> SIGSEGV \(address '
        r'not mapped\)', out), out)
    t.check('segfault: three children killed, each counted', len(re.findall(
        r'exited: [0-9]+ faults \(.* 1 SIGSEGV/EFAULT', out)) == 3 and out.count('killed by signal 11') == 3, out)

    # ---- stack growth ----
    t.run('pagewatch /vtest/vm-stack-growth 48 > /tmp/sg.txt')
    out = t.file('/tmp/sg.txt')
    sf = [x for x in faults(out) if '(stack rw-' in x[2]]
    grew = [x for x in sf if 'the stack grew down to' in x[2]]
    t.check('stack: faults going down, demand-zero, the region grows below 128 KiB',
            len(sf) >= 40 and all('demand-zero' in x[2] for x in sf) and len(grew) >= 8 and
            all(b[1] < a[1] for a, b in zip(sf, sf[1:])), out)

    # ---- mmap, munmap, touch again ----
    t.run('pagewatch -v /vtest/vm-mmap 2 > /tmp/mm.txt')
    out = t.file('/tmp/mm.txt')
    t.check('mmap/munmap: 2 frames freed, 2 TLB entries, then SIGSEGV', re.search(
        r'munmap\(0x[0-9a-f]+, 8 KiB\) = 0: 2 present pages unmapped, 2 frames back to the free pool, 2 TLB entries '
        r'invalidated', out) and re.search(r'TLB: invlpg for 2 pages in', out) and
        re.search(r'\(no region: nothing mapped .*-> SIGSEGV \(address not mapped\)', out), out)

    # ---- brk ----
    t.run('pagewatch /vtest/vm-brk 8 > /tmp/brk.txt')
    out = t.file('/tmp/brk.txt')
    m = re.search(r'brk: heap end (0x[0-9a-f]+) -> (0x[0-9a-f]+) \(\+[0-9]+ KiB\): heap region now', out)
    hf = [x for x in faults(out) if '(heap rw-)' in x[2]]
    t.check('brk: the heap grows, then its pages fault in', m and len(hf) >= 16 and
            all(int(m.group(1), 16) <= x[1] < int(m.group(2), 16) or 'grew' in out for x in hf[:4]), out)

    # ---- sparse: virtual vs resident ----
    ok, out = t.run('pagewatch /vtest/vm-sparse 64 16 > /tmp/sp.txt; cat /tmp/sp.txt')
    sp = [x for x in faults(out) if '(mmap rw-)' in x[2]]
    t.check('sparse: 4 faults 16 MiB apart, each with a new page table', len(sp) == 4 and
            all('page-table page' in x[2] for x in sp) and
            re.search(r'after touching: virtual size [0-9]+ KiB, resident [0-9]+ KiB', out), out)
    m = re.search(r'after touching: virtual size ([0-9]+) KiB, resident ([0-9]+) KiB', out)
    t.check('sparse: virtual size >= 64 MiB, resident < 1 MiB', m and int(m.group(1)) >= 65536 and
            int(m.group(2)) < 1024, out)

    # ---- locality: the same number of faults either way ----
    ok, out = t.run('/vtest/vm-locality 64')
    c = re.findall(r'vm-locality: (row-major|column-major) +64 pages: ([0-9]+) page faults, ([0-9]+) ms', out)
    t.check('locality: both orders fault each page once', len(c) == 2 and
            all(64 <= int(x[1]) <= 70 for x in c), out)

    # ---- -A: frames ----
    t.run('pagewatch -A /vtest/vm-demand-zero 2 > /tmp/fr.txt')
    out = t.file('/tmp/fr.txt')
    t.check('-A: frame accounting', re.search(
        r'frames \(page fault\): [23] allocated \([12] for page tables\) \[0x[0-9a-f]+\]; free [0-9]+ of [0-9]+, '
        r'[0-9]+ mapped by user programs', out) and re.search(r'frames \(exit\): [0-9]+ freed', out), out)

    # ---- step mode and slow motion are kernel pacing (user/lib/watch.h) ----
    start = len(g.text())
    g.send('pagewatch -S /vtest/vm-demand-zero 8')
    g.expect(r'step mode', 20)
    time.sleep(2)

    def shown():       # the viewer's lines (not the echo, its status line or the program's own output)
        return len([l for l in strip(g.text()[start:]).split('\n') if l.strip() and not
                    re.match(r'pagewatch -S|\[pagewatch|vm-demand-zero: ', l)])
    counts = [shown()]
    for k in range(4):
        g.type('s')
        time.sleep(1.5)
        counts.append(shown())
    held = 'touched 8 pages' not in strip(g.text()[start:])
    g.type(' ')                                   # SPACE: run to the end
    okp = g.expect(PROMPT, 60)
    out = strip(g.text()[start:])
    t.check('pagewatch -S: the program is held, never more than one event per key (%s), then SPACE runs '
            'on' % counts, okp and held and counts[0] <= 1 and all(b - a <= 1 for a, b in zip(counts, counts[1:]))
            and counts[-1] >= counts[0] + 2 and 'touched 8 pages twice' in out and re.search(r'^pagewatch: 8 faults', out, re.M),
            out)
    t.run('time -p pagewatch -K /vtest/vm-demand-zero 8 > /dev/null 2> /tmp/fast.txt')
    ok, fast = t.run('cat /tmp/fast.txt')
    ok, slow = t.run('time -p pagewatch -K -s 100 /vtest/vm-demand-zero 8 > /tmp/slow.txt 2> /tmp/slowerr.txt; '
                     'cat /tmp/slowerr.txt', timeout=120)
    mf, ms = re.search(r'real ([0-9.]+)', fast), re.search(r'real ([0-9.]+)', slow)
    nev = len(re.findall(r'^\[ *[0-9]+\.[0-9]{3}\] ', t.file('/tmp/slow.txt'), re.M))
    t.check('pagewatch -s 100: the program really waits (%s s with, %s s without; %d events)' % (
            ms and ms.group(1), mf and mf.group(1), nev),
            mf and ms and nev >= 8 and float(ms.group(1)) >= nev * 0.1 * 0.7 and
            float(ms.group(1)) > 4 * float(mf.group(1)), fast + slow)

    # ---- -p: attach to a running process ----
    ok, out = t.run('/vtest/vm-demand-zero 12 150 > /dev/null & sleep 1; pagewatch -p $! > /tmp/att.txt; '
                    'cat /tmp/att.txt', timeout=60)
    t.check('-p: the regions at attach, then the remaining faults, then the exit',
            re.search(r'region 1 of [0-9]+: 0x400000-', out) and
            re.search(r'\(mmap rw-\) -> demand-zero', out) and re.search(r'exited: [0-9]+ faults', out), out)

    # ---- system-wide (root) ----
    ok, out = t.run('pagewatch -K -d 4 > /tmp/sys.txt & sleep 1; /vtest/vm-demand-zero 3 > /dev/null; wait; '
                    'grep -c "vm-demand-zero(.*(mmap rw-) -> demand-zero" /tmp/sys.txt', timeout=60)
    t.check('system-wide: sees another process', re.search(r'^3$', out, re.M), out)

    # ---- as an ordinary user: own commands yes, others' processes no ----
    ok, out = t.run('su student -c "pagewatch /vtest/vm-demand-zero 2"')
    t.check('student: pagewatch of an own command', len([x for x in faults(out) if '(mmap rw-)' in x[2]]) == 2, out)
    ok, out = t.run('su student -c "pagewatch -p 1"')
    t.check('student: pagewatch -p 1 refused', 'not your process' in out, out)
    ok, out = t.run('su student -c "pagewatch -d 1"')
    t.check('student: system-wide refused', 'needs root' in out, out)

    # ---- tracing off: no VM events ----
    ok, out = t.run('/vtest/vt_off')
    t.check('tracing off / masked / not traced: no VM events (vt_off)', 'VTOFF PASSED' in out, out)

    # ---- memwatch ----
    ok, out = t.run('memwatch -b -n 3 -d 300 -p')
    rows = re.findall(r'^ +[0-9]+\.[0-9] +([0-9]+) +([0-9]+) +([0-9]+) +([0-9]+) +([0-9]+) +([0-9]+) +[0-9]+ +[0-9]+ '
                      r'+[0-9]+$', out, re.M)
    t.check('memwatch -b: header, 3 lines of numbers, processes', len(rows) == 3 and
            re.search(r'TIME_S +FREE_KIB +USER_KIB +SHARED +PT_KIB +KHEAP_KIB +KERNEL_KIB +FAULTS/S', out) and
            re.search(r'pid +1 init +resident +[0-9]+ pages +page tables +[0-9]+', out) and
            all(int(r[0]) > 0 and int(r[1]) > 0 and int(r[3]) > 0 for r in rows), out)
    ok, out = t.run('/vtest/vm-demand-zero 30 100 > /dev/null & sleep 1; memwatch -b -n 1 -p | grep vm-demand; wait')
    m = re.search(r'pid +[0-9]+ vm-demand-zero +resident +([0-9]+) pages +page tables +([0-9]+)', out)
    t.check('memwatch: a running process with its resident and page-table pages', m and int(m.group(1)) >= 18 and
            int(m.group(2)) >= 7, out)

    # ---- pmap ----
    ok, out = t.run('pmap $$')
    rows = re.findall(r'^([0-9a-f]{16}) +([0-9]+)K ([r-][w-][x-][s-]-) (.*)$', out, re.M)
    tot = re.search(r'^ total +([0-9]+)K', out, re.M)
    kinds = [r[3] for r in rows]
    t.check('pmap: code, data, heap and stack of the shell, ascending, total = sum', ok and tot and
            'sh (code)' in kinds and 'sh (data and bss)' in kinds and '[ heap ]' in kinds and
            kinds[-1] == '[ stack ]' and [r[0] for r in rows] == sorted(r[0] for r in rows) and
            any(r[2] == 'r-x--' and r[3] == 'sh (code)' for r in rows) and
            sum(int(r[1]) for r in rows) == int(tot.group(1)), out)
    ok, out = t.run('/vtest/vm-demand-zero 30 100 > /dev/null & sleep 1; pmap -x $!; echo "rc=$?"; wait')
    xr = re.findall(r'^[0-9a-f]{16} +([0-9]+) +([0-9]+) +([0-9]+) ([r-][w-][x-][s-]-) (.*)$', out, re.M)
    xt = re.search(r'^total kB +([0-9]+) +([0-9]+) +([0-9]+)', out, re.M)
    t.check('pmap -x: resident never above size, a partly touched region, totals add up', 'rc=0' in out and xr and xt and
            all(int(r[1]) <= int(r[0]) and int(r[2]) <= int(r[1]) for r in xr) and
            any(0 < int(r[1]) < int(r[0]) for r in xr) and
            sum(int(r[0]) for r in xr) == int(xt.group(1)) and sum(int(r[1]) for r in xr) == int(xt.group(2)) and
            re.search(r'[0-9]+ regions; [0-9]+ KiB of page tables', out), out)
    ok, out = t.run('/usr/demo/thread-deadlock > /dev/null 2>&1 & sleep 1; pmap $!; kill $!; wait')
    t.check('pmap: a guard page and a stack for each of two threads', out.count('[ anon, no access ]') >= 2 and
            out.count('[ anon ]') >= 2, out)
    ok, out = t.run('pmap 99999; echo "rc=$?"; pmap 2; echo "rc=$?"; pmap; echo "rc=$?"')
    t.check('pmap: no such process and a kernel thread exit 1, no PID is a usage error',
            out.count('rc=1') == 2 and 'rc=2' in out and 'usage: pmap' in out, out)

    # ---- mallocwatch ----
    ok, out = t.run('mallocwatch /vtest/alloc-coalesce')
    t.check('mallocwatch: split, then coalescing on both sides', out.count('split: a free block of') >= 3 and
            'coalesce: merged with the free block AFTER it' in out and
            'coalesce: merged with the free blocks on BOTH sides' in out and
            re.search(r'^  heap \|\.+\| 64 KiB at 0x', out, re.M), out)
    ok, out = t.run('mallocwatch /vtest/alloc-fragmentation')
    t.check('mallocwatch: holes, fragmentation 40%, the heap grows', re.search(
        r'free 3360 bytes in 7 blocks, largest 2016; fragmentation 40%', out) and
        'the heap was too small: sbrk grew it by 64 KiB' in out and
        re.search(r'^  free list: 224 -> 224', out, re.M), out)
    ok, out = t.run('mallocwatch /bin/true; echo rc=$?')
    t.check('mallocwatch: a program without malloc calls', 'no records' in out and 'rc=0' in out, out)
    g.quit()


def icount(odir, expect):
    orig = subprocess.Popen

    def popen(cmd, *a, **k):
        if cmd and cmd[0].startswith('qemu-system'):
            cmd = list(cmd) + ['-icount', 'shift=0']
        return orig(cmd, *a, **k)
    k36serial.subprocess.Popen = popen
    g = Guest(odir)
    t = T(g)
    if not login(g, t):
        g.quit()
        return
    ok, out = t.run('/ttest/tr_bench 100000', timeout=600)
    m = re.search(r'TRBENCH getpid n=100000 best_of_5 total_ns=[0-9]+ per_call_ns=([0-9]+)', out)
    t.check('overhead: getpid = %d instructions with tracing off (-icount shift=0)' % expect,
            m and int(m.group(1)) == expect, out)
    if m:
        print('    measured: %s instructions per getpid round trip' % m.group(1))
    g.quit()


def main():
    odir = sys.argv[1]
    if len(sys.argv) > 3 and sys.argv[2] == 'icount':
        icount(odir, int(sys.argv[3]))
    else:
        functional(odir)
    print('%d checks, %d failed' % (len(results), results.count(False)))
    return 0 if results and all(results) else 1


if __name__ == '__main__':
    sys.exit(main())
