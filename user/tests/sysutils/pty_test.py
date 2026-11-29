#!/usr/bin/env python3
"""pty_test.py ROOT - interactive tests of less, man and top on the build host.

Runs each program on a pseudo-terminal (80x24), types keys, and checks what is on the
screen (a small VT100 emulator below understands what these programs print: cursor
positioning, erase line/screen, SGR) and that the terminal modes are restored when the
program exits. ROOT is the installed tree (BUILD_DIR/user-root); the programs are the
kern36 binaries, which run natively on x86-64 Linux. Exit status 0 if all checks pass."""
import os, pty, re, select, signal, struct, sys, termios, time, fcntl, tempfile, shutil

ROOT = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else '/')
BIN = os.path.join(ROOT, 'bin')
ROWS, COLS = 24, 80
failures = 0
checks = 0


class Screen:
    def __init__(self):
        self.g = [[' '] * COLS for _ in range(ROWS)]
        self.bold = [[False] * COLS for _ in range(ROWS)]
        self.r = self.c = 0
        self.b = False
        self.pend = b''

    def feed(self, data):
        data = self.pend + data
        self.pend = b''
        i = 0
        while i < len(data):
            ch = data[i]
            if ch == 0x1b:
                m = re.match(rb'\x1b\[([?0-9;]*)([@-~])', data[i:])
                if not m:
                    if len(data) - i < 16: self.pend = data[i:]; return
                    i += 1; continue
                self.csi(m.group(1).decode(), chr(m.group(2)[0]))
                i += m.end(); continue
            if ch == 13: self.c = 0
            elif ch == 10: self.r = min(self.r + 1, ROWS - 1) if self.r < ROWS - 1 else self.scroll()
            elif ch == 8: self.c = max(0, self.c - 1)
            elif ch >= 32:
                if self.c >= COLS: self.c = 0; self.r = self.r + 1 if self.r < ROWS - 1 else self.scroll()
                self.g[self.r][self.c] = chr(ch) if ch < 128 else '?'
                self.bold[self.r][self.c] = self.b
                self.c += 1
            i += 1

    def scroll(self):
        self.g.pop(0); self.g.append([' '] * COLS)
        self.bold.pop(0); self.bold.append([False] * COLS)
        return ROWS - 1

    def csi(self, p, f):
        priv = p.startswith('?')
        args = [int(x) if x else 0 for x in p.lstrip('?').split(';')] if p.lstrip('?') else []
        a0 = args[0] if args else 0
        if priv: return
        if f == 'H':
            self.r = max(1, a0 or 1) - 1
            self.c = max(1, args[1] if len(args) > 1 and args[1] else 1) - 1
        elif f == 'K':
            for k in range(self.c, COLS): self.g[self.r][k] = ' '; self.bold[self.r][k] = False
        elif f == 'J':
            rng = range(ROWS) if a0 == 2 else range(self.r + 1, ROWS)
            if a0 != 2:
                for k in range(self.c, COLS): self.g[self.r][k] = ' '
            for rr in rng: self.g[rr] = [' '] * COLS
        elif f == 'm':
            for a in args or [0]:
                if a == 0 or a == 22: self.b = False
                elif a == 1: self.b = True

    def row(self, r): return ''.join(self.g[r]).rstrip()
    def text(self): return '\n'.join(self.row(r) for r in range(ROWS))


class Term:
    def __init__(self, argv, env=None, cwd=None):
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            e = dict(os.environ)
            e.update({'TERM': 'vt100', 'PATH': BIN + ':' + os.environ.get('PATH', ''), 'LC_ALL': 'C'})
            e.pop('LESS', None); e.pop('PAGER', None); e.pop('MANPAGER', None)
            if env: e.update(env)
            if cwd: os.chdir(cwd)
            os.execve(argv[0], argv, e)
        fcntl.ioctl(self.fd, termios.TIOCSWINSZ, struct.pack('HHHH', ROWS, COLS, 0, 0))
        self.before = termios.tcgetattr(self.fd)
        self.scr = Screen()
        self.status = None

    def pump(self, secs=0.3):
        end = time.time() + secs
        while True:
            left = end - time.time()
            if left <= 0: break
            r, _, _ = select.select([self.fd], [], [], left)
            if not r: break
            try: d = os.read(self.fd, 65536)
            except OSError: break
            if not d: break
            self.scr.feed(d)

    def wait_for(self, pattern, secs=5):
        end = time.time() + secs
        while time.time() < end:
            if re.search(pattern, self.scr.text(), re.M): return True
            self.pump(0.1)
        return bool(re.search(pattern, self.scr.text(), re.M))

    def send(self, s, settle=0.3):
        os.write(self.fd, s.encode() if isinstance(s, str) else s)
        self.pump(settle)

    def finish(self, secs=5):
        end = time.time() + secs
        while time.time() < end:
            pid, st = os.waitpid(self.pid, os.WNOHANG)
            if pid: self.status = st; break
            self.pump(0.1)
        if self.status is None:
            os.kill(self.pid, signal.SIGKILL); os.waitpid(self.pid, 0); return False
        return True

    def modes_restored(self):
        try: now = termios.tcgetattr(self.fd)
        except termios.error: return True      # slave closed: nothing left in raw mode
        return now[:6] == self.before[:6]


def check(cond, what):
    global failures, checks
    checks += 1
    if not cond:
        failures += 1
        print('FAIL', what)


def run_less():
    d = tempfile.mkdtemp()
    with open(os.path.join(d, 'nums'), 'w') as f:
        for i in range(1, 201): f.write('line %d\n' % i)
        f.write('x' * 170 + 'END\n')                   # a line that wraps onto three rows
    t = Term([os.path.join(BIN, 'less'), 'nums'], cwd=d)
    check(t.wait_for(r'^line 1$'), 'less: first screen shows line 1')
    check(re.search(r'nums lines 1-23', t.scr.row(23)) is not None, 'less: status line "nums lines 1-23": %r' % t.scr.row(23))
    t.send(' ')
    check(t.scr.row(0) == 'line 24', 'less: space moves a page forward (%r)' % t.scr.row(0))
    t.send('b')
    check(t.scr.row(0) == 'line 1', 'less: b moves back')
    t.send('j'); t.send('j')
    check(t.scr.row(0) == 'line 3', 'less: j j moves two lines')
    t.send('k')
    check(t.scr.row(0) == 'line 2', 'less: k moves back a line')
    t.send('\x1b[B', 0.4)
    check(t.scr.row(0) == 'line 3', 'less: Down arrow')
    t.send('\x1b[A', 0.4)
    check(t.scr.row(0) == 'line 2', 'less: Up arrow')
    t.send('G')
    check('END' in t.scr.row(22) and '(END)' in t.scr.row(23), 'less: G goes to the end (%r / %r)' % (t.scr.row(22), t.scr.row(23)))
    check(t.scr.row(20).startswith('x' * 80) and t.scr.row(21).startswith('x' * 80), 'less: a long line wraps')
    check('/201' in t.scr.row(23), 'less: total line count after G (%r)' % t.scr.row(23))
    t.send('g')
    check(t.scr.row(0) == 'line 1', 'less: g goes to the top')
    t.send('/line 1[0-9]5\r')
    check(t.scr.row(0) == 'line 105', 'less: /regex finds line 105 (%r)' % t.scr.row(0))
    t.send('n')
    check(t.scr.row(0) == 'line 115', 'less: n finds the next match (%r)' % t.scr.row(0))
    t.send('N')
    check(t.scr.row(0) == 'line 105', 'less: N searches backward')
    t.send('/nomatchzzz\r')
    check('Pattern not found' in t.scr.row(23), 'less: "Pattern not found"')
    t.send('50g')
    check(t.scr.row(0) == 'line 50', 'less: 50g goes to line 50')
    t.send('-N')
    check(re.match(r'^ +50 line 50$', t.scr.row(0)) is not None, 'less: -N toggles line numbers (%r)' % t.scr.row(0))
    t.send('h')
    check('less - keys' in t.scr.text(), 'less: h shows the help')
    t.send('x'); t.send('q')
    check(t.finish(), 'less: q quits')
    check(t.status is not None and os.WIFEXITED(t.status) and os.WEXITSTATUS(t.status) == 0, 'less: exit status 0')
    check(t.modes_restored(), 'less: terminal modes restored')

    # stdin is a pipe: keys come from the terminal (stderr)
    t = Term(['/bin/sh', '-c', '%s/seq 1 100 | %s/less' % (BIN, BIN)])
    check(t.wait_for(r'^1$'), 'less: reads a pipe')
    t.send('G')
    check(t.scr.row(22) == '100', 'less: G on a pipe (%r)' % t.scr.row(22))
    t.send('q')
    check(t.finish(), 'less on a pipe: q quits')
    check(t.modes_restored(), 'less on a pipe: terminal modes restored')

    # bold passes through
    with open(os.path.join(d, 'bold'), 'w') as f: f.write('\x1b[1mHEAD\x1b[0m plain\n')
    t = Term([os.path.join(BIN, 'less'), 'bold'], cwd=d)
    t.wait_for('HEAD')
    check(t.scr.row(0) == 'HEAD plain' and t.scr.bold[0][0] and not t.scr.bold[0][6], 'less: ANSI bold passes through')
    t.send('q'); t.finish()
    shutil.rmtree(d)


def run_man():
    man = os.path.join(ROOT, 'usr', 'share', 'man')
    t = Term([os.path.join(BIN, 'man'), 'less'], env={'MANPATH': man})
    check(t.wait_for(r'^LESS\(1\) +kern36 manual +LESS\(1\)$'), 'man: page header on the screen')
    r = [i for i in range(24) if t.scr.row(i) == 'NAME']
    check(bool(r) and t.scr.bold[r[0]][0], 'man: headings in bold (through less)')
    t.send(' ')
    check(not t.scr.row(0).startswith('LESS(1)'), 'man: space pages forward in the pager')
    t.send('/^EXIT STATUS\r')
    check(t.scr.row(0) == 'EXIT STATUS', 'man: search for a heading in the pager (%r)' % t.scr.row(0))
    t.send('q')
    check(t.finish(), 'man: q in the pager ends man')
    check(t.status is not None and os.WEXITSTATUS(t.status) == 0, 'man: exit status 0')
    check(t.modes_restored(), 'man: terminal modes restored')
    t = Term([os.path.join(BIN, 'man'), 'top'], env={'MANPATH': man, 'PAGER': 'cat'})
    t.finish()
    check(t.wait_for('SEE ALSO') and 'ps(1), kill(1)' in t.scr.text(), 'man: PAGER=cat prints directly')


def run_top():
    t = Term([os.path.join(BIN, 'top'), '-d', '0.5'])
    check(t.wait_for(r'^top - .* load average'), 'top: header line')
    check(t.wait_for(r'^Tasks: +\d+ total'), 'top: Tasks line')
    check(t.wait_for(r'PID USER +PR S +%CPU'), 'top: column headings')
    t.send('h')
    check(t.wait_for('top - keys'), 'top: h shows help')
    t.send('x', 0.8)
    t.send('M', 0.8)
    check(t.wait_for(r'^top - '), 'top: back after help, sorted by memory')
    t.send('s', 0.3)
    check(t.wait_for('Delay between updates'), 'top: s asks for the delay')
    t.send('1\r', 0.8)
    t.send('q')
    check(t.finish(), 'top: q quits')
    check(t.status is not None and os.WIFEXITED(t.status) and os.WEXITSTATUS(t.status) == 0, 'top: exit status 0')
    check(t.modes_restored(), 'top: terminal modes restored')
    # k: kill a process from inside top
    victim = os.fork()
    if victim == 0:
        os.execv(os.path.join(BIN, 'sleep'), ['sleep', '60'])
    t = Term([os.path.join(BIN, 'top'), '-d', '0.5'])
    t.wait_for(r'^top - ')
    t.send('k'); t.send('%d\r' % victim); t.send('9\r', 0.6)
    pid, st = 0, 0
    for _ in range(30):
        pid, st = os.waitpid(victim, os.WNOHANG)
        if pid: break
        time.sleep(0.1)
    check(pid == victim and os.WIFSIGNALED(st) and os.WTERMSIG(st) == 9, 'top: k sends a signal')
    if not pid: os.kill(victim, 9); os.waitpid(victim, 0)
    t.send('q'); t.finish()
    check(t.modes_restored(), 'top (after k): terminal modes restored')


run_less()
run_man()
run_top()
print('interactive tests: %d checks, %d failed' % (checks, failures))
sys.exit(1 if failures else 0)
