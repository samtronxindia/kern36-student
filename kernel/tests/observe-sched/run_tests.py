#!/usr/bin/env python3
"""run_tests.py - the scheduling/process observation tests (kernel/tests/observe-sched).

    python3 kernel/tests/observe-sched/run_tests.py O_DIR

O_DIR must hold disk.img and a k36fs.img built with ROOTFS_EXTRA=<the tr_pace program>
(run.sh does all of that). Boots QEMU through user/tools/k36serial.py's Guest, logs in as
root, types commands at the console, prints one PASS/FAIL line per check and a summary.
Exit status 0 only if everything passed."""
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
        if not ok:
            self.g.type('\x03')
            time.sleep(1)
            self.g.send('')
            self.g.expect(PROMPT, 15)
        return ok, out

    def check(self, name, ok, detail=''):
        results.append(bool(ok))
        print(('PASS ' if ok else 'FAIL ') + name + ('' if ok else '\n    ' + repr(detail[-2000:])), flush=True)
        return ok

    def since(self, start):
        return strip(self.g.text()[start:])


def ev_lines(out):
    return [l for l in out.split('\n') if re.match(r'^\[ *[0-9]+\.[0-9]{3}\] ', l)]


def ms_col(out, tag, col):
    """A column of schedwatch's totals table for the row whose tag is `tag`."""
    for l in out.split('\n'):
        f = l.split()
        if len(f) >= 11 and f[0] == tag:
            try:
                return int(f[col].rstrip('*'))
            except ValueError:
                return None
    return None


def main():
    g = Guest(sys.argv[1])
    t = T(g)
    ok = g.expect(r'login: $', 120)
    if ok:
        g.send('root')
        ok = g.expect(r'Password: ', 30) and (g.send('root') or True) and g.expect(PROMPT, 60)
    if not t.check('boot and login as root', ok, strip(g.text())):
        g.quit()
        return 1
    t.run('cd /tmp')

    # ---- kernel level: events and pacing (tr_pace) ----
    for name in ('events', 'block', 'signals', 'step', 'slow', 'pause', 'mode', 'watchdog'):
        ok, out = t.run('/ttest/tr_pace ' + name, timeout=120)
        t.check('tr_pace %s' % name, ok and ('TRPACE %s OK' % name) in out and 'FAIL' not in out, out)
    for name in ('kill', 'exit'):
        ok, out = t.run('/ttest/tr_pace %s; echo alive' % name, timeout=60)
        t.check('tr_pace %s: the owner dies while held, the system goes on' % name,
                ok and ('TRPACE %s OK' % name) in out and ('TRPACE %s child finished' % name) in out
                and re.search(r'^alive$', out, re.M), out)
    ok, out = t.run('su student -c "/ttest/tr_pace perm"')
    t.check('tr_pace perm (as student)', 'TRPACE perm OK' in out and 'FAIL' not in out, out)

    # ---- narrate ----
    ok, out = t.run('narrate -K /usr/demo/proc-fork-wait')
    lines = ev_lines(out)
    pats = [r'the viewer starts /usr/demo/proc-fork-wait as pid [0-9]+ \(it forked, then called exec\)',
            r'pid ([0-9]+) \(proc-fork-wait\) calls fork: new child pid ([0-9]+)',
            r'is blocked: waiting for (its child [0-9]+|one of its children) to exit',
            r'exited with 7; it is a zombie until its parent',
            r'collects its child pid [0-9]+ \(proc-fork-wait\) with wait \(it exited with 7\)']
    i = 0
    for l in lines:
        if i < len(pats) and re.search(pats[i], l): i += 1
    t.check('narrate: fork, block on the child, exit, wait in order', i == len(pats), out)
    t.check('narrate: the demo ran normally', 'the child exited with 7; my x is still 100' in out, out)

    ok, out = t.run('narrate -K -k signal /usr/demo/proc-signal')
    t.check('narrate: signals sent, handled, ignored, default action',
            re.search(r'sends SIGUSR1 to pid [0-9]+ .*pending until it next returns to user mode', out)
            and re.search(r'gets SIGUSR1: its handler at 0x[0-9a-f]+ runs', out)
            and re.search(r'sends SIGINT to pid [0-9]+ .*it ignores it: discarded', out)
            and re.search(r'gets SIGTERM: the default action terminates it', out), out)

    # stepping with keys typed at the console: one event per key
    start = len(g.text())
    g.send('narrate -S -k proc /usr/demo/proc-fork-wait')
    g.expect(r'step mode', 20)
    time.sleep(2)
    counts = [len(ev_lines(t.since(start)))]
    for k in range(3):
        g.type('s')
        time.sleep(1.5)
        counts.append(len(ev_lines(t.since(start))))
    g.type(' ')                                   # SPACE: run to the end
    okp = g.expect(PROMPT, 60)
    out = t.since(start)
    t.check('narrate -S: one event per key (%s), SPACE runs to the end' % counts,
            okp and counts == [1, 2, 3, 4] and 'my x is still 100' in out, out)

    # Ctrl+C while the system is held
    start = len(g.text())
    g.send('narrate -S /usr/demo/sched-cpu-io 300 20')
    g.expect(r'step mode', 20)
    time.sleep(2)
    g.type('\x03')
    okp = g.expect(PROMPT, 30)
    ok2, out2 = t.run('echo still-alive; ps')
    t.check('Ctrl+C while held: the viewer and the command end, the system goes on',
            okp and 'still-alive' in out2 and 'sched-cpu-io' not in out2, t.since(start))

    # slow motion: 200 ms per scheduling decision
    t0 = time.time()
    ok, out = t.run('narrate -K -s 200 -k run /usr/demo/sched-convoy 40 5', timeout=120)
    n = len(ev_lines(out))
    dt = time.time() - t0
    t.check('narrate -s 200: %d decisions took %.1f s' % (n, dt), ok and n >= 5 and dt >= n * 0.2 * 0.7, out)

    # ---- schedwatch: the convoy under fifo and rr, switched at run time ----
    ok, out = t.run('schedwatch -P fifo,rr -w 60 /usr/demo/sched-convoy', timeout=120)
    fifo = out.split('policy fifo', 1)[-1].split('policy rr', 1)[0]
    rr = out.split('policy rr', 1)[-1]
    fa, fb, fc = ms_col(fifo, 'A', 10), ms_col(fifo, 'B', 10), ms_col(fifo, 'C', 10)
    ra, rb, rc = ms_col(rr, 'A', 10), ms_col(rr, 'B', 10), ms_col(rr, 'C', 10)
    t.check('schedwatch -P fifo: convoy, B and C wait for A (turnaround A %s B %s C %s)' % (fa, fb, fc),
            None not in (fa, fb, fc) and 250 <= fa < fb < fc and ms_col(fifo, 'B', 9) >= 250, fifo)
    t.check('schedwatch -P rr: B and C finish early (turnaround A %s B %s C %s)' % (ra, rb, rc),
            None not in (ra, rb, rc) and rb < 150 and rc < 150 and ra > 250, rr)
    t.check('schedwatch: Gantt chart and totals', 'Gantt chart' in out and 'average response' in out
            and re.search(r'^cpu +[ABC]', fifo, re.M) and '(policy default restored)' in out, out)
    ok, out = t.run('/ttest/tr_pace setsched mlfq')
    t.check('K36TR_SETSCHED: mlfq at run time', 'policy now mlfq' in out, out)
    ok, out = t.run('narrate -K -k prio /usr/demo/sched-interactive 1200', timeout=120)
    t.check('mlfq: the hogs sink to level 2, a boost lifts them, the editor stays on top',
            re.search(r'\(hog1\) used up its time allotment at level 1 and moves down to level 2', out)
            and re.search(r'\(hog[12]\) gets a priority boost: back up to level 0', out)
            and not re.search(r'\(editor\) used up', out), out)
    ok, out = t.run('narrate -K -k run /usr/demo/sched-cpu-io 100 5 | head -20')
    t.check('mlfq: RUN events show levels', re.search(r'\(cpu, level [0-2]\) is now running', out), out)
    t.run('/ttest/tr_pace setsched default')
    ok, out = t.run('schedwatch -K /usr/demo/sched-cpu-io 100 10', timeout=120)
    t.check('schedwatch live: one line per decision with the ready queue',
            re.search(r'^ +[0-9]+\.[0-9] \|.*\| (cpu|io) runs.*\| ', out, re.M) and 'what happened' in out, out)

    # ---- procwatch ----
    ok, out = t.run('procwatch -K /usr/demo/proc-zombie 1', timeout=60)
    t.check('procwatch: the zombie in the tree, then collected',
            re.search(r'`- [0-9]+ proc-zombie +ZOMBIE \(exited with 3\)', out)
            and 'it was a zombie for' in out, out)
    ok, out = t.run('procwatch -K -b /usr/demo/proc-orphan; sleep 1', timeout=60)
    t.check('procwatch -b: the orphan adopted by init and collected by it',
            re.search(r'is an orphan: its parent pid [0-9]+ \(proc-orphan\) exited; init \(pid 1\) adopts it', out)
            and re.search(r'pid 1 \(init\) collects its child', out), out)

    # ---- demos and the launcher ----
    ok, out = t.run('demo')
    names = ['proc-exec', 'proc-fork-bomb-limited', 'proc-fork-wait', 'proc-orphan', 'proc-signal',
             'proc-zombie', 'sched-convoy', 'sched-cpu-io', 'sched-interactive']
    t.check('demo lists the demos with a line each',
            all(re.search(r'^  %s +\S' % n, out, re.M) for n in names), out)
    ok, out = t.run('demo -i sched-convoy')
    t.check('demo -i shows what it demonstrates', 'OSTEP chapter 7' in out and 'What to point at' in out, out)
    ok, out = t.run('demo proc-exec')
    m = re.search(r'proc-exec: I am pid ([0-9]+)', out)
    t.check('demo proc-exec: the same pid after exec', m and ('sh: I am pid %s:' % m.group(1)) in out, out)
    ok, out = t.run('demo proc-fork-bomb-limited 3; ps | wc -l', timeout=60)
    t.check('demo proc-fork-bomb-limited: 8 processes, then all gone',
            out.count('one of 8 processes now') == 4, out)

    ok, out = t.run('su student -c "narrate -K /usr/demo/proc-fork-wait" | tail -3')
    t.check('narrate as student for an own command', 'narrate:' in out and 'events' in out, out)
    ok, out = t.run('su student -c "schedwatch -a -d 1"')
    t.check('schedwatch -a as student: refused', 'needs root' in out, out)

    t.run('sync')
    g.send('poweroff')
    g.expect(r'powering off|halted', 60)
    g.quit()
    npass = sum(results)
    print('%d of %d checks passed' % (npass, len(results)))
    return 0 if npass == len(results) else 1


if __name__ == '__main__':
    sys.exit(main())
