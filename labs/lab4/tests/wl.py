# Helpers for the lab 4 tests: parse the output of user/bin/workload.
import re
import statistics
from gradelib import Fail, NotAttempted, expect


class Workload:
    def __init__(self, text):
        self.text = text
        self.jobs, self.segs, self.res, self.prio, self.io = {}, [], {}, [], {}
        for line in text.split('\n'):
            w = line.split()
            if not w:
                continue
            try:
                if w[0] == 'job':
                    self.jobs[w[1]] = {'pid': int(w[3]), 'arrive': int(w[5]), 'run': int(w[7])}
                elif w[0] == 'seg':
                    self.segs.append((int(w[1]), int(w[2]), w[3]))
                elif w[0] == 'result':
                    self.res[w[1]] = {k: int(v) for k, v in zip(w[2::2], w[3::2])}
                elif w[0] == 'prio':
                    t = int(w[1])
                    self.prio.append((t, {kv.split('=')[0]: int(kv.split('=')[1]) for kv in w[2:]}))
                elif w[0] == 'io':
                    self.io[w[1]] = {k: int(v) for k, v in zip(w[2::2], w[3::2])}
            except (IndexError, ValueError):
                raise Fail('could not understand this line of workload output: %r' % line)
        if not self.jobs or not self.res:
            raise Fail('workload printed no results; its output was:\n' + text[-1500:])
        for j, r in self.res.items():
            if r['first'] < 0 or r['done'] < 0:
                raise Fail('job %s never ran (the trace has no segment for it): is the job ever put on '
                           'the ready queue and returned by pick_next?' % j)

    def runs(self):
        """Job segments merged: [(job, start, length)], other processes and idle left out."""
        out = []
        for start, length, who in self.segs:
            if who in self.jobs:
                if out and out[-1][0] == who and start <= out[-1][1] + out[-1][2] + 1:
                    out[-1] = (who, out[-1][1], start + length - out[-1][1])
                else:
                    out.append((who, start, length))
        return out

    def order(self):
        return [r[0] for r in self.runs()]

    def chart(self, scale=None):
        """A one-line Gantt chart for messages: one letter per `scale` ms."""
        end = max((s + l for s, l, _ in self.segs), default=0)
        scale = scale or max(1, (end + 79) // 80)
        cells = []
        for c in range(0, end, scale):
            used = {}
            for s, l, who in self.segs:
                o = min(s + l, c + scale) - max(s, c)
                if o > 0:
                    used[who] = used.get(who, 0) + o
            best = max(used, key=used.get) if used else ' '
            cells.append(best[0] if best in self.jobs else ('.' if best == '.' else '-'))
        return '    cpu: %s   (1 char = %d ms; "." idle, "-" other)' % (''.join(cells), scale)

    def table(self):
        return '\n'.join('    %s: arrive %d first %d done %d response %d turnaround %d' % (
            j, r['arrive'], r['first'], r['done'], r['response'], r['turnaround']) for j, r in self.res.items())

    def describe(self):
        return 'what happened:\n%s\n%s' % (self.chart(), self.table())

    def check(self, cond, msg):
        expect(cond, msg + '\n  ' + self.describe())


# The kernel boots with the default policy instead when the selected one cannot run any
# process at all (kernel/sched/sched.c, policy_can_pick): then the tests of that boot did not
# measure the student's policy, and say so in one line.
NOT_RUNNING = re.compile(r'sched: policy (\w+) cannot run any process')


def wl(c):
    m = NOT_RUNNING.search(c.log or '')
    if m:
        p = m.group(1)
        raise NotAttempted('%s_pick_next() returns no process even when one is queued (as the starter code does), '
                           'so the kernel booted with the default policy and this %s test did not run' % (p, p.upper()))
    c.r.expect_exit(0, hint='workload itself failed')
    return Workload(c.r.stdout)
