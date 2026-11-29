#!/usr/bin/env python3
"""run_ios_tests.py - the observe-iosync tests: lockwatch, iowatch, the demos and the raw
events of kinds 48-63.

    python3 kernel/tests/observe-iosync/run_ios_tests.py O_DIR

O_DIR must hold disk.img and a k36fs.img built with ROOTFS_EXTRA=<ios-root>
(kernel/tests/observe-iosync/run.sh does all of that). Boots QEMU through
user/tools/k36serial.py's Guest class, logs in as root and types commands at the console.
Prints one PASS/FAIL line per check and a summary; exit status 0 only if all passed."""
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

    def check(self, name, ok, detail=''):
        results.append(bool(ok))
        print(('PASS ' if ok else 'FAIL ') + name + ('' if ok else '\n    ' + repr(detail[-1800:])), flush=True)
        return ok

    def has_in_order(self, name, out, patterns):
        lines = out.split('\n')
        i = 0
        for p in patterns:
            while i < len(lines) and not re.search(p, lines[i]):
                i += 1
            if i == len(lines):
                return self.check(name, False, 'missing %r in:\n%s' % (p, out))
            i += 1
        return self.check(name, True)

    def ios(self, name, cmd, timeout=240):
        """Run a test program that prints IOS lines: one check per line."""
        ok, out = self.run(cmd, timeout)
        lines = [l for l in out.split('\n') if l.startswith('IOS ')]
        for l in lines:
            m = re.match(r'IOS (\S+) (OK|FAIL) (.*)', l)
            if m:
                self.check('%s: %s: %s' % (name, m.group(1), m.group(3)), m.group(2) == 'OK', out)
            elif ' INFO ' in l:
                print('     ' + l, flush=True)
        self.check(name + ': ran to the end', any(re.match(r'IOS \S+ (DONE|FAILED)$', l) for l in lines) and ok, out)
        return out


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

    # ---- raw events ----
    t.ios('pipe events', '/ios/ios_pipe all')
    t.ios('pipe events (kernel lock, lab 6)', '/ios/ios_pipe lab6', timeout=300)
    t.ios('block and journal events', '/ios/ios_fs fsync')
    t.ios('journal checkpoint', '/ios/ios_fs checkpoint', timeout=300)
    t.ios('tracing off', '/ios/ios_off')

    # ---- lockwatch ----
    ok, out = t.run('lockwatch /ios/sync-prodcons -n 8 -d 100', timeout=120)
    t.has_in_order('lockwatch: the writer blocks, the reader wakes it, the writer continues', out, [
        r'BLOCKS writing 4096 bytes to pipe [0-9]+: it is full \(',
        r'sleeps on "pipe [0-9]+ not_full"',
        r'wakes everybody waiting on "pipe [0-9]+ not_full" \(1 process\)',
        r'continues writing pipe [0-9]+ after waiting [0-9.]+ (us|ms): 4096 bytes transferred'])
    t.check('lockwatch: summary with the pipe and its condition variable',
            '== lockwatch summary ==' in out and re.search(r'^pipe +[0-9]+ +0 +[1-9][0-9]* ', out, re.M)
            and re.search(r'^"?pipe [0-9]+ not_full"? +[1-9]', out, re.M), out)
    ok, out = t.run('lockwatch /ios/sync-pipe-eof eof', timeout=60)
    t.has_in_order('lockwatch: reader blocks, EOF when the last writer closes', out, [
        r'BLOCKS reading pipe [0-9]+: it is empty',
        r'closes the last write end of pipe [0-9]+: readers now see end of file',
        r'continues reading pipe [0-9]+ after waiting [0-9.]+ (us|ms): 0 bytes transferred'])
    ok, out = t.run('lockwatch -q /ios/sync-pipe-eof epipe', timeout=60)
    t.check('lockwatch -q: only the summary, EPIPE counted',
            not re.search(r'^\[', out, re.M) and re.search(r'^pipe +[0-9]+ .* +1 ', out, re.M), out)
    ok, out = t.run('lockwatch /ios/sync-deadlock', timeout=60)
    t.check('sync-deadlock: two blocked readers, then the parent reports the deadlock',
            len(re.findall(r'BLOCKS reading pipe', out)) >= 2 and 'DEADLOCK' in out, out)
    ok, out = t.run('/ios/sync-deadlock -f', timeout=60)
    t.check('sync-deadlock -f: no deadlock', 'no deadlock' in out, out)
    ok, out = t.run('lockwatch -a -q /bin/lab6test counter', timeout=300)
    t.check('lockwatch -a CMD: the kernel lock of lab 6 in the summary',
            'lab6_counter_lock' in out and re.search(r'lab6_counter_lock +[0-9]+ +[1-9][0-9]*', out), out)
    ok, out = t.run('su student -c "lockwatch -a -q true"')
    t.check('lockwatch -a as a user: refused', 'needs root' in out, out)

    # ---- the demos ----
    ok, out = t.run('/ios/sync-race -n 20')
    t.check('sync-race: updates are lost without a lock',
            re.search(r'counter = ([0-9]+), expected 40: updates were LOST', out) and
            int(re.search(r'counter = ([0-9]+)', out).group(1)) < 40, out)
    ok, out = t.run('/ios/sync-race -l -n 20')
    t.check('sync-race -l: no update lost with the pipe lock', 'counter = 40, expected 40: no update lost' in out, out)
    ok, out = t.run('/ios/sync-pipe-eof forgot', timeout=60)
    t.check('sync-pipe-eof forgot: EOF never comes, reported after 3 s', 'holds a write end' in out or 'holds a write end' in out.replace('\n', ' '), out)
    ok, out = t.run('/ios/sync-pipe-eof epipe', timeout=60)
    t.check('sync-pipe-eof epipe: write fails with a broken pipe', 'Broken pipe' in out, out)

    # ---- step mode and slow motion are kernel pacing (user/lib/watch.h) ----
    for viewer, prog, done, pre in (
            ('lockwatch', '/ios/sync-prodcons -n 8 -d 100', 'producer: done', ''),
            ('iowatch', '/ios/io-sequential', 'read [0-9]+ blocks in order', '/ios/io-sequential > /dev/null; ')):
        g = t.g
        if pre:
            t.run(pre.rstrip('; '))
        start = len(g.text())
        g.send('%s -S %s' % (viewer, prog))
        g.expect(r'step mode', 20)
        time.sleep(2)

        def shown():
            return len(re.findall(r'^\[ *[0-9]+\.[0-9]{6}\] ', strip(g.text()[start:]), re.M))
        counts = [shown()]
        for k in range(4):
            g.type('s')
            time.sleep(1.5)
            counts.append(shown())
        held = not re.search(done, strip(g.text()[start:]))
        g.type(' ')                                 # SPACE: run to the end
        okp = g.expect(PROMPT, 90)
        out = strip(g.text()[start:])
        # one paced event per key; the unpaced lines that belong to it (a broadcast, a release) come with it
        t.check('%s -S: the program is held, a few lines per key (%s), SPACE runs on' % (viewer, counts),
                okp and held and counts[0] <= 1 and all(0 <= b - a <= 3 for a, b in zip(counts, counts[1:]))
                and counts[-1] >= 3 and re.search(done, out) and '== %s summary ==' % viewer in out, out)
    for viewer, prog, kind in (('lockwatch', '/ios/sync-prodcons -n 8 -d 5', 'x'),
                               ('iowatch', '/ios/io-sequential', 'x')):
        t.run('time -p %s -K %s > /dev/null 2> /tmp/fast.txt' % (viewer, prog))
        ok, fast = t.run('cat /tmp/fast.txt')
        ok, slow = t.run('time -p %s -K -s 100 %s > /tmp/slow.txt 2> /tmp/slowerr.txt; cat /tmp/slowerr.txt'
                         % (viewer, prog), timeout=240)
        mf, ms = re.search(r'real ([0-9.]+)', fast), re.search(r'real ([0-9.]+)', slow)
        txt = t.run('cat /tmp/slow.txt')[1]
        nev = len(re.findall(r'^\[ *[0-9]+\.[0-9]{6}\] ', txt, re.M))
        t.check('%s -s 100: the program really waits (%s s with, %s s without; %d lines)' % (
                viewer, ms and ms.group(1), mf and mf.group(1), nev),
                mf and ms and nev >= 8 and float(ms.group(1)) >= nev * 0.1 * 0.7 and
                float(ms.group(1)) > 3 * float(mf.group(1)), fast + slow)

    # ---- iowatch ----
    ok, out = t.run('/ios/io-sequential > /dev/null; iowatch /ios/io-sequential', timeout=120)
    t.check('iowatch io-sequential: sequential reads of 4 KiB',
            len(re.findall(r'read +4 KiB at sector [0-9]+ +of \S+: .*\(sequential\)', out)) >= 25
            and re.search(r'sequential: [0-9]+ of [0-9]+ requests', out), out)
    ok, out = t.run('iowatch /ios/io-random', timeout=120)
    t.check('iowatch io-random: jumps',
            len(re.findall(r'\(jump of [+-][0-9]+ sectors\)', out)) >= 15, out)
    ok, out = t.run('iowatch -j /ios/io-fsync', timeout=120)
    t.has_in_order('iowatch -j io-fsync: write-ahead logging in order', out, [
        r'journal: block [0-9]+ was changed and joins transaction',
        r'journal: committing transaction [0-9]+: step 1, its [0-9]+ blocks are written to the JOURNAL first',
        r'write +4 KiB at sector [0-9]+ +of \S+: .*\[journal\]',
        r'flush the write cache',
        r'journal: step 2: the copies in the journal are on the disk',
        r'write +4 KiB at sector [0-9]+ +of \S+: .*\[journal\]',
        r'journal: step 3: the commit record of transaction [0-9]+ is written',
        r'flush the write cache',
        r'journal: transaction [0-9]+ is COMMITTED'])
    t.check('iowatch -j: summary counts journal writes', re.search(r'writes into the journal area: [1-9]', out), out)

    ok, out = t.run('sync')
    g.send('poweroff')
    time.sleep(3)
    g.quit()
    npass = sum(results)
    print('IOSYNC TESTS: %d passed, %d failed' % (npass, len(results) - npass))
    return 0 if npass == len(results) else 1


if __name__ == '__main__':
    sys.exit(main())
