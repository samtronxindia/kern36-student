#!/usr/bin/env python3
"""run_trace_tests.py - the kernel tracing tests (strace, ktrace, dmesg, k36_trace_*).

    python3 kernel/tests/trace/run_trace_tests.py O_DIR

O_DIR must hold disk.img and a k36fs.img built with ROOTFS_EXTRA=<the test programs>
(kernel/tests/trace/run.sh does all of that). Boots QEMU through user/tools/k36serial.py's
Guest class, logs in as root, types commands at the console over the serial port, and prints
one PASS/FAIL line per check and a summary. Exit status 0 only if everything passed."""
import os, re, sys, time
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', '..', '..', 'user', 'tools'))
from k36serial import Guest   # noqa: E402

ANSI = re.compile(r'\x1b\[[0-9;?]*[A-Za-z]')
PROMPT = r'[$#] $'
results = []


def strip(s):
    return ANSI.sub('', s).replace('\r', '')


class T:
    def __init__(self, g):
        self.g = g

    def run(self, cmd, timeout=90):
        """Type cmd, wait for the prompt; return (ok, output without the echoed command)."""
        start = len(self.g.text())
        self.g.send(cmd)
        ok = self.g.expect(PROMPT, timeout)
        out = strip(self.g.text()[start:])
        out = out.split('\n', 1)[1] if '\n' in out else ''
        out = re.sub(r'[^\n]*' + PROMPT.replace('$', '') + r'\s*$', '', out)  # the next prompt
        if not ok:
            self.g.type('\x03')
            time.sleep(0.5)
            self.g.send('')
            self.g.expect(PROMPT, 10)
        return ok, out

    def check(self, name, ok, detail=''):
        results.append(bool(ok))
        print(('PASS ' if ok else 'FAIL ') + name + ('' if ok else '\n    ' + repr(detail[-1500:])), flush=True)
        return ok

    def has_in_order(self, name, out, patterns):
        """PASS if the regexes match lines of out in this order."""
        lines = out.split('\n')
        i = 0
        for p in patterns:
            while i < len(lines) and not re.search(p, lines[i]):
                i += 1
            if i == len(lines):
                return self.check(name, False, 'missing %r in:\n%s' % (p, out))
            i += 1
        return self.check(name, True)


def main():
    odir = sys.argv[1]
    g = Guest(odir)
    t = T(g)
    ok = g.expect(r'login: $', 120)
    if ok:
        g.send('root')
        ok = g.expect(r'Password: ', 30)
        g.send('root')
        ok = ok and g.expect(PROMPT, 60)
    if not t.check('boot and login as root', ok, strip(g.text())):
        g.quit()
        return 1
    t.run('cd /tmp')

    # ---- strace of a known program: the calls in order, with the right results ----
    ok, out = t.run('strace -o /tmp/st1 /ttest/tr_hello; echo status=$?; cat /tmp/st1')
    t.has_in_order('strace: calls of tr_hello in order with results', out, [
        r'^execve\("/ttest/tr_hello", 0x[0-9a-f]+, 0x[0-9a-f]+\) +=  ?0$',
        r'^write\(1, "hello, tracer\\n", 14\) += 14$',
        r'^open\("/no/such/file", O_RDONLY\) += -1 ENOENT \(No such file or directory\)$',
        r'^getpid\(\) += [0-9]+$',
        r'^close\(99\) += -1 EBADF \(Bad file descriptor\)$',
        r'^syscall_1299\(0x1, 0x2, 0x3, 0, 0, 0\) += -1 ENOSYS \(Function not implemented\)$',
        r'^exit_group\(3\) += \?$',
        r'^\+\+\+ exited with 3 \+\+\+$'])
    t.check('strace: exits with the status of the traced program', 'status=3' in out, out)
    t.check('strace: no events from strace itself', not re.search(r'k36_trace_read|wait4', out), out)

    # ---- -e, -c ----
    ok, out = t.run('strace -e write,close -o /tmp/st2 /ttest/tr_hello; cat /tmp/st2')
    t.check('strace -e: only the selected calls',
            re.search(r'^write\(1, ', out, re.M) and re.search(r'^close\(99\)', out, re.M)
            and not re.search(r'^(open|getpid|execve)\(', out, re.M), out)
    ok, out = t.run('strace -c /ttest/tr_hello')
    t.check('strace -c: summary table',
            re.search(r'% time +seconds +usecs/call +calls +errors syscall', out)
            and re.search(r'^ *[0-9]+\.[0-9]{2} +[0-9]+\.[0-9]{6} +[0-9]+ +1 +1 open$', out, re.M)
            and re.search(r'^ *[0-9]+\.[0-9]{2} +[0-9]+\.[0-9]{6} +[0-9]+ +1 +write$', out, re.M)
            and re.search(r'^100\.00 +[0-9.]+ +[0-9]+ +[0-9]+ total$', out, re.M), out)

    # ---- -f follows a fork; without -f the child is not traced ----
    ok, out = t.run('strace -f -o /tmp/st3 /ttest/tr_fork; cat /tmp/st3')
    m = re.search(r'^fork\(\) += ([0-9]+)$', out, re.M)
    child = m.group(1) if m else 'NONE'
    t.check('strace -f: fork returns the child pid', m is not None, out)
    t.check('strace -f: the child\'s write', re.search(
        r'^\[pid +%s\] write\(1, "child\\n", 6\) += 6$' % child, out, re.M), out)
    t.check('strace -f: the child\'s exit', re.search(
        r'^\[pid +%s\] \+\+\+ exited with 7 \+\+\+$' % child, out, re.M), out)
    t.check('strace -f: the parent waits and exits',
            re.search(r'wait4\(%s, ' % child, out) and
            re.search(r'^write\(1, "parent\\n", 7\) += 7$', out, re.M) and
            re.search(r'^\+\+\+ exited with 0 \+\+\+$', out, re.M), out)
    ok, out = t.run('strace -o /tmp/st4 /ttest/tr_fork; cat /tmp/st4')
    t.check('strace without -f: the child is not traced',
            re.search(r'^fork\(\)', out, re.M) and '"child' not in out and '[pid' not in out, out)

    # ---- strace -p ----
    ok, out = t.run('sleep 2 & strace -p $!', timeout=60)
    t.check('strace -p: attach to a running process and see it exit',
            re.search(r'Process [0-9]+ attached', out) and
            re.search(r'\+\+\+ exited with 0 \+\+\+', out) and 'detached' in out, out)

    # ---- set-user-ID programs: a user's strace stops seeing them at exec ----
    ok, out = t.run('su student -c "strace -o /tmp/st5 /bin/su -x"; echo BEGIN; cat /tmp/st5; echo END')
    trace = out.split('BEGIN', 1)[-1].split('END', 1)[0]
    t.check('strace as a user: a set-user-ID program is not traced after exec',
            re.search(r'^execve\("/bin/su", .*= \?$', trace, re.M) and 'usage' not in trace
            and not re.search(r'^write\(2', trace, re.M), out)
    ok, out = t.run('strace -o /tmp/st6 /bin/su -x; cat /tmp/st6')
    t.check('strace as root: the same program is traced',
            re.search(r'^write\(2, "usage: su', out, re.M), out)

    # ---- permissions ----
    ok, out = t.run('su student -c "strace -p 1"')
    t.check('strace -p 1 as a user: not permitted', 'Operation not permitted' in out, out)
    ok, out = t.run('su student -c "ktrace -d 1"')
    t.check('ktrace system-wide as a user: refused', 'needs root' in out, out)
    ok, out = t.run('su student -c "/ttest/tr_ctl perm"')
    t.check('k36_trace_ctl permission rules (as a user)', 'TRCTL perm OK' in out, out)
    ok, out = t.run('su student -c "strace -o /tmp/st7 /ttest/tr_hello"; cat /tmp/st7')
    t.check('strace as a user: own program works', re.search(r'^getpid\(\) += [0-9]+$', out, re.M), out)

    # ---- the system calls themselves ----
    for name in ('overflow', 'off', 'mask', 'busy'):
        ok, out = t.run('/ttest/tr_ctl ' + name, timeout=180)
        t.check('k36_trace: ' + name, ok and ('TRCTL %s OK' % name) in out, out)

    # ---- ktrace ----
    ok, out = t.run('ktrace /ttest/tr_fault')
    t.check('ktrace: a page fault (ring 3 -> ring 0) and its return',
            re.search(r'tr_fault\([0-9]+\) +ring3 -> ring0  fault    #PF addr=0x[0-9a-f]+ rip=0x[0-9a-f]+ \(write, not present\)', out)
            and re.search(r'ring0 -> ring3  iret     after #PF$', out, re.M) and re.search(r'^\[[ 0-9.]+\] tr_fault\([0-9]+\) +ring0 -> ring3  iret     after #PF$', out, re.M), out)
    t.check('ktrace: a context switch',
            re.search(r'--  +switch   tr_fault\([0-9]+\) -> [^ ]+\([0-9]+\)  \(tr_fault sleeps\)', out), out)
    t.check('ktrace: system calls in and out',
            re.search(r'ring3 -> ring0  syscall  mmap\(NULL, 0x4000, PROT_READ\|PROT_WRITE', out)
            and re.search(r'ring0 -> ring3  return   0x[0-9a-f]+  \(mmap\)', out)
            and re.search(r'exit     exited with 0', out), out)
    t.check('ktrace: no timer ticks by default', 'timer' not in out, out)
    ok, out = t.run('ktrace -t -k irq -d 1', timeout=60)
    t.check('ktrace -t: timer interrupts, system-wide',
            len(re.findall(r'ring[03] -> ring0  irq      0xf0 timer', out)) > 100, out[:2000])
    # keyboard interrupts (PS/2 through QEMU's monitor), which arrive in the idle thread,
    # in kernel mode: "ring0 -> ring0"
    start = len(g.text())
    g.send('ktrace -k irq -d 3 > /tmp/k1; grep keyboard /tmp/k1 | head -2')
    time.sleep(1.5)
    g.monitor('sendkey a')
    ok = g.expect(PROMPT, 60)
    out = strip(g.text()[start:])
    g.monitor('sendkey backspace')
    time.sleep(0.5)
    t.check('ktrace: a keyboard interrupt, system-wide',
            re.search(r'ring[03] -> ring0  irq      0x31 keyboard', out), out)
    ok, out = t.run('ktrace -c -d 3', timeout=60)
    t.check('ktrace -c: per-second counts',
            re.search(r'^\[ +[0-9]+s\] syscalls [0-9]+  faults [0-9]+  switches [0-9]+  exits [0-9]+  irqs [0-9]+ \(.*0xf0 timer [0-9]+', out, re.M), out)
    ok, out = t.run('ktrace -d 1 >/dev/null', timeout=60)
    t.check('ktrace system-wide (root): runs and stops', re.search(r'ktrace: [0-9]+ events, [0-9]+ lost', out), out)

    # ---- dmesg ----
    ok, out = t.run('dmesg | head -3; dmesg | grep -c .')
    t.check('dmesg: the boot log with times', re.search(r'^\[ +[0-9]+\.[0-9]{6}\] ', out, re.M)
            and 'kern36 booting' in out, out)
    ok, out = t.run('dmesg -t | grep "kern36 booting"')
    t.check('dmesg -t: without times', re.search(r'^kern36 booting', out, re.M), out)

    # ---- the cost when off (report only) ----
    ok, out = t.run('/ttest/tr_bench 300000', timeout=180)
    m = re.search(r'per_call_ns=([0-9]+)', out)
    t.check('getpid loop runs (tracing off): %s ns per call' % (m.group(1) if m else '?'), m, out)

    ok, out = t.run('sync')
    g.send('poweroff')
    time.sleep(3)
    g.quit()
    npass = sum(results)
    print('TRACE TESTS: %d passed, %d failed' % (npass, len(results) - npass))
    return 0 if npass == len(results) else 1


if __name__ == '__main__':
    sys.exit(main())
