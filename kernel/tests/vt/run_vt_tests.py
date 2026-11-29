#!/usr/bin/env python3
"""run_vt_tests.py - the virtual console tests (kernel/tests/vt).

    python3 kernel/tests/vt/run_vt_tests.py O_DIR ps2|usb

Boots O_DIR/disk.img + O_DIR/k36fs.img (the normal image: /etc/inittab starts a login on
tty1 ... tty4) in QEMU with
    ps2  the PS/2 keyboard (q35's i8042), no USB at all;
    usb  no PS/2 controller (-machine q35,i8042=off) and a USB keyboard on an xHCI
         controller: what UTM shows a guest when "Force PS/2 controller" is off.
The serial line is tty1 (logged in as root over it, as every suite does); keys are pressed
with the QEMU monitor's `sendkey` (they go to whichever keyboard the machine has), and what
the screen shows is read back from `screendump` (screen.py matches the console font).
Prints one PASS/FAIL line per check and a summary; exit status 0 only if all passed."""
import os, re, sys, time
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, '..', 'usb'))
from usbqemu import Guest    # noqa: E402
import screen                 # noqa: E402

ANSI = re.compile(r'\x1b\[[0-9;?]*[A-Za-z]')
EVENT = re.compile(r'^\[ *[0-9]+\.[0-9]{3}\] ')
results = []
O = MODE = None


def strip(s):
    return ANSI.sub('', s).replace('\r', '')


def check(name, ok, detail=''):
    results.append(bool(ok))
    print(('PASS ' if ok else 'FAIL ') + '[%s] %s' % (MODE, name) +
          ('' if ok else '\n    ' + repr(str(detail)[-1500:])), flush=True)
    return ok


class VT:
    def __init__(self, g):
        self.g = g
        self.n = 0

    def screen(self):
        self.n += 1
        p = os.path.join(O, 'vt-%s-%d.ppm' % (MODE, self.n))
        if os.path.exists(p):
            os.unlink(p)
        self.g.hmp('screendump ' + p)
        for _ in range(50):
            if os.path.exists(p) and os.path.getsize(p) > 0:
                break
            time.sleep(0.1)
        time.sleep(0.2)
        rows = screen.text_rows(p)
        os.unlink(p)
        return rows

    def wait_screen(self, pattern, timeout=20):
        """Poll the screen until pattern matches its text (rows joined by newlines)."""
        rx = re.compile(pattern, re.M)
        end = time.time() + timeout
        text = ''
        while time.time() < end:
            text = '\n'.join(self.screen())
            if rx.search(text):
                return True, text
            time.sleep(0.5)
        return False, text

    def sh(self, cmd, timeout=60):
        """A command on tty1 over the serial line; its output (without the command line)."""
        out = strip(self.g.shell(cmd, timeout=timeout))
        i = out.find(cmd + '\n')             # after the echoed command line (the line editor
        if i >= 0:                             # may have redrawn it first)
            out = out[i + len(cmd) + 1:]
        lines = out.split('\n')
        return '\n'.join(lines[:-1])          # without the next prompt

    def active(self):
        return self.sh('chvt -q').strip()

    def key(self, k, wait=0.6):
        self.g.key(k)
        time.sleep(wait)

    def type(self, text):
        self.g.type(text, delay=0.02)


def last_line(text):
    lines = [l for l in text.split('\n') if l.strip()]
    return lines[-1] if lines else ''


def run(g):
    v = VT(g)
    g.expect(r'login: $', 120)
    g.serial_send('root\n')
    g.expect(r'[Pp]assword: ', 20)
    g.serial_send('root\n')
    g.expect(r'# $', 30)
    check('boot: login prompt on the serial line names tty1', g.seen(r'kern36 \(tty1\) login: '), g.text()[-500:])
    if MODE == 'usb':
        check('usb: no PS/2 controller, a USB keyboard', g.seen(r'ps2kbd: no i8042') and g.seen(r'keyboard \(boot protocol\)'),
              g.text()[-3000:])
    else:
        check('ps2: the i8042 keyboard', g.seen(r'ps2kbd: i8042 ready'), g.text()[-3000:])

    # ---- the basics, over the serial line (tty1) ----
    out = v.sh('tty; chvt -q; ps')
    check('tty1: tty prints /dev/tty1, the active console is 1', out.startswith('/dev/tty1\n1\n'), out)
    check('ps: init and this shell on tty1, logins on tty2..tty4',
          re.search(r'^\s*1 tty1 .* init$', out, re.M) and re.search(r'tty1 .* sh$', out, re.M) and
          all(re.search(r'tty%d .* login$' % n, out, re.M) for n in (2, 3, 4)), out)
    out = v.sh('ls -l /dev/console /dev/tty /dev/tty1 /dev/tty2 /dev/tty3 /dev/tty4')
    check('devfs: /dev/tty1..4 (4,N root:tty 0620), /dev/console 5,1, /dev/tty 5,0',
          all(re.search(r'^crw--w---- 1 root tty +4, %d .* /dev/tty%d$' % (n, n), out, re.M) for n in (1, 2, 3, 4)) and
          re.search(r'5, 1 .* /dev/console$', out, re.M) and re.search(r'^crw-rw-rw- .* 5, 0 .* /dev/tty$', out, re.M), out)
    ok, text = v.wait_screen(r'tty1 root@kern36:~# tty; chvt -q; ps', 10)
    check('screen: tty1 shows the serial session', ok, text)

    # ---- switching with every key form ----
    forms = [('alt-f2', '2', r'kern36 \(tty2\) login:'), ('ctrl-alt-f3', '3', r'kern36 \(tty3\) login:'),
             ('alt-right', '4', r'kern36 \(tty4\) login:'), ('alt-right', '1', r'tty1 root@kern36'),
             ('alt-left', '4', r'kern36 \(tty4\) login:'), ('alt-left', '3', r'kern36 \(tty3\) login:'),
             ('ctrl-alt-f1', '1', r'tty1 root@kern36'), ('alt-f4', '4', r'kern36 \(tty4\) login:'),
             ('ctrl-alt-f2', '2', r'kern36 \(tty2\) login:'), ('alt-f1', '1', r'tty1 root@kern36')]
    for k, want, pat in forms:
        v.key(k)
        a = v.active()
        ok, text = v.wait_screen(pat, 10)
        check('switch with %s: console %s on the screen' % (k, want), a == want and ok, 'active %r\n%s' % (a, text))
    v.key('f2')
    v.key('alt-f9')
    check('plain F2 and Alt+F9 (no console 9) do not switch', v.active() == '1')
    # keys still reach tty1 normally afterwards: no stuck Alt (Left is an arrow again)
    start = len(g.text())
    v.type('echo ab')
    v.key('left', 0.2)
    v.type('X\n')
    try:
        g.expect(r'\naXb\r?\n', 10)
        ok = True
    except TimeoutError:
        ok = False
    check('after switching: typed keys reach tty1, Left is an arrow (no stuck Alt)', ok, strip(g.text()[start:]))
    out = v.sh('chvt 3; chvt -q; chvt 9; echo status=$?; chvt 1; chvt -q')
    check('chvt N switches, chvt -q tells, chvt 9 fails',
          re.search(r'^3\nchvt: there is no console 9\nstatus=1\n1$', out, re.M), out)
    out = v.sh('su student -c "chvt 2; chvt -q"; chvt 1')
    check('chvt works for a normal user', out.strip().endswith('\n2'), out)

    # ---- a login on tty2 with the keyboard ----
    v.key('alt-f2')
    v.type('root\n')
    time.sleep(1)
    v.type('root\n')
    ok, text = v.wait_screen(r'^tty2 root@kern36:~#$', 30)
    check('tty2: log in with the keyboard', ok, text)
    v.type('tty; ps\n')
    ok, text = v.wait_screen(r'^/dev/tty2$(.|\n)*tty2 +[0-9:]+ sh$(.|\n)*tty2 root@kern36:~#$', 15)
    check('tty2: tty and ps name tty2', ok, text)
    out = v.sh('ps')
    check('ps on tty1 shows the tty2 shell', re.search(r'tty2 .* sh$', out, re.M) and not re.search(r'tty2 .* login$', out, re.M), out)
    check('the tty2 session never reached the serial line', 'tty2 root@kern36' not in strip(g.text()))

    # ---- output to an inactive console is not drawn until it is shown ----
    v.sh('echo MARK-$((6*7))-HIDDEN > /dev/tty1')    # tty1 itself: on the screen? no, tty2 is active
    text = '\n'.join(v.screen())
    check('output to tty1 while tty2 is shown: not drawn', 'MARK-42-HIDDEN' not in text, text)
    v.key('alt-f1')
    ok, text = v.wait_screen(r'MARK-42-HIDDEN', 5)
    check('... and there after switching to tty1', ok, text)
    v.sh('echo MARK-$((6*8))-TWO > /dev/tty2')
    text = '\n'.join(v.screen())
    check('output to tty2 while tty1 is shown: not drawn', 'MARK-48-TWO' not in text, text)
    v.key('alt-f2')
    ok, text = v.wait_screen(r'MARK-48-TWO', 5)
    check('... and there after switching to tty2', ok, text)

    # ---- Ctrl+C, Ctrl+D act on the active console only ----
    v.type('\n')
    v.type('sleep 40\n')
    time.sleep(1)
    g.serial_send('sleep 6; echo T1-END\n')
    time.sleep(1)
    t0 = time.time()
    v.key('ctrl-c')
    ok, text = v.wait_screen(r'sleep 40\n(.|\n)*\^C(.|\n)*^tty2 root@kern36:~#$', 5)
    check('Ctrl+C on the keyboard interrupts tty2\'s sleep', ok and time.time() - t0 < 5, text)
    try:
        g.expect(r'\nT1-END\r?\n', 15)
        ok = time.time() - t0 > 3.5
    except TimeoutError:
        ok = False
    check('... and not tty1\'s (it ran to the end)', ok and '^C' not in strip(g.text()[-300:]), strip(g.text()[-300:]))
    g.expect(r'# $', 10)
    v.type('sleep 40\n')
    time.sleep(1)
    start = len(g.text())
    g.serial_send('sleep 30\n')
    time.sleep(1)
    g.serial_send('\x03')
    try:
        g.expect(r'\^C(.|\n)*# $', 5)
        ok = True
    except TimeoutError:
        ok = False
    text = '\n'.join(v.screen())
    check('Ctrl+C on the serial line interrupts tty1 only', ok and last_line(text).endswith('# sleep 40'), strip(g.text()[start:]) + '\n' + text)
    v.key('ctrl-backslash')
    ok, text = v.wait_screen(r'sleep 40\n(.|\n)*\^\\(.|\n)*^tty2 root@kern36:~#$', 5)
    check('Ctrl+\\ on the keyboard ends tty2\'s sleep', ok, text)
    g.serial_send('cat > /tmp/c1\n')
    time.sleep(0.5)
    g.serial_send('from-tty1\n')
    v.type('cat > /tmp/c2\n')
    time.sleep(0.5)
    v.type('from-tty2\n')
    v.key('ctrl-d')
    ok, text = v.wait_screen(r'from-tty2\ntty2 root@kern36:~#$', 5)
    check('Ctrl+D ends cat on tty2', ok, text)
    time.sleep(0.5)
    check('... while cat on tty1 still reads', not re.search(r'from-tty1\r?\n[^\n]*# $', g.text()), strip(g.text()[-200:]))
    g.serial_send('\x04')
    g.expect(r'# $', 10)
    out = v.sh('cat /tmp/c1 /tmp/c2')
    check('both files have their own console\'s text', out == 'from-tty1\nfrom-tty2', out)

    # ---- a full-screen program survives switching away and back ----
    v.type('vi /tmp/v.txt\n')
    time.sleep(1.5)
    v.type('ihello from vi on tty2')
    v.key('esc')
    ok, before = v.wait_screen(r'^hello from vi on tty2$', 10)
    check('vi runs on tty2', ok, before)
    v.key('alt-f1')
    v.sh('ls /bin; echo TTY1-BUSY')
    ok, text = v.wait_screen(r'TTY1-BUSY', 5)
    check('tty1 shown while vi waits on tty2', ok and 'hello from vi' not in text, text)
    v.key('alt-f2')
    after = '\n'.join(v.screen())
    check('back on tty2: vi\'s screen is intact', after == before, before + '\n----\n' + after)
    v.type('o')
    v.type('second line')
    v.key('esc')
    v.type(':wq\n')
    ok, text = v.wait_screen(r'tty2 root@kern36:~#$', 10)
    out = v.sh('cat /tmp/v.txt')
    check('vi still takes keys after the switch and saves', ok and out == 'hello from vi on tty2\nsecond line', out + '\n' + text)
    v.type('top\n')
    ok, before = v.wait_screen(r'PID USER .*COMMAND', 10)
    v.key('alt-f3')
    v.key('alt-f2', 1.5)
    ok2, after = v.wait_screen(r'PID USER .*COMMAND', 10)
    v.type('q')
    ok3, text = v.wait_screen(r'tty2 root@kern36:~#$', 10)
    check('top on tty2: redraws after a switch away and back, q quits', ok and ok2 and ok3, after + '\n' + text)

    # ---- a viewer on tty2 steps a program on tty1 (pacing) ----
    v.type('clear\n')
    start = len(g.text())
    g.serial_send("sh -c 'echo PID=$$; sleep 10; exec /usr/demo/proc-fork-wait'\n")
    m = g.expect(r'PID=([0-9]+)', 10)
    pid = m.group(1)
    t0 = time.time()
    v.type('narrate -S -k proc -p %s\n' % pid)
    ok, text = v.wait_screen(r'step mode', 15)
    check('narrate -S -p on tty2 attaches to the program on tty1', ok, text)
    while time.time() - t0 < 12:
        time.sleep(0.5)
    time.sleep(2)
    held = 'the child exited with 7' not in g.text()[start:]
    n0 = len([l for l in v.screen() if EVENT.match(l)])
    check('the program on tty1 is held after its first event', held and n0 >= 1, n0)
    counts = [n0]
    for k in range(2):
        v.key('s', 1.5)
        counts.append(len([l for l in v.screen() if EVENT.match(l)]))
    check('keys typed on tty2 step the program (one event per key)', counts[1] > counts[0] and counts[2] > counts[1], counts)
    before = [l for l in v.screen() if EVENT.match(l)]
    v.key('alt-f1')
    ok, text = v.wait_screen(r'PID=%s' % pid, 5)
    check('switching to tty1 while the system is held', ok, text)
    v.key('alt-f2', 1)
    after = [l for l in v.screen() if EVENT.match(l)]
    check('back on tty2 while held: the viewer\'s lines are intact', before == after, (before, after))
    v.key('s', 1.5)
    n = len([l for l in v.screen() if EVENT.match(l)])
    check('and the next key still steps', n > len(after), (len(after), n))
    v.key('spc')
    try:
        g.expect(r'the child exited with 7; my x is still 100', 30)
        ok = True
    except TimeoutError:
        ok = False
    check('SPACE (run) lets the program on tty1 finish', ok, strip(g.text()[start:]))
    g.expect(r'# $', 15)
    ok, text = v.wait_screen(r'tty2 root@kern36:~#$', 15)
    if not ok:
        v.type('q')
        ok, text = v.wait_screen(r'tty2 root@kern36:~#$', 10)
    check('narrate ends on tty2', ok, text)

    # ---- logging out of tty2: init starts a new login there ----
    v.type('exit\n')
    ok, text = v.wait_screen(r'kern36 \(tty2\) login:$', 15)
    check('exit on tty2: a fresh login prompt (respawn)', ok, text)
    v.key('alt-f1')
    out = v.sh('ps; chvt -q')
    check('back to tty1; tty2 has a login again', re.search(r'tty2 .* login$', out, re.M) and out.endswith('\n1'), out)
    g.serial_send('poweroff\n')            # a clean shutdown, so that fsck finds the disk clean
    try:
        g.qemu.wait(60)
    except Exception:
        pass


def main():
    global O, MODE
    O, MODE = sys.argv[1], sys.argv[2]
    if MODE == 'usb':
        g = Guest(O, xhci='qemu-xhci', no_ps2=True, devices=['usb-kbd,bus=xhci.0'], tag='vt-usb')
    else:
        g = Guest(O, xhci=None, tag='vt-ps2')
    try:
        run(g)
    except Exception as e:     # a timeout in the middle: report it, do not hide the others
        check('unexpected error: %s' % e, False, strip(g.text()[-2000:]))
    finally:
        g.quit()
    print('vt [%s]: %d PASS, %d FAIL' % (MODE, sum(results), len(results) - sum(results)), flush=True)
    return 0 if all(results) else 1


if __name__ == '__main__':
    sys.exit(main())
