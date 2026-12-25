#!/usr/bin/env python3
"""k36serial.py - drive kern36's console over QEMU's serial port (host-side test helper).

    python3 user/tools/k36serial.py O_DIR [SCRIPT]

Boots O_DIR/disk.img + O_DIR/k36fs.img in QEMU (no display) with the serial port on
O_DIR/ser.sock and the monitor on O_DIR/mon.sock, waits for the shell prompt, then runs
SCRIPT (a file of lines; default: read from stdin):
    send TEXT        type TEXT followed by Enter (\\n, \\t, \\x03 ... escapes allowed)
    type TEXT        type TEXT without Enter
    expect REGEX     wait (up to 120 s) until REGEX appears in the output since the last expect
    sleep SECONDS
    key NAME         QEMU monitor "sendkey NAME" (PS/2 keyboard path, e.g. ctrl-c, ret, a)
    quit             stop QEMU (also done at the end)
Everything the guest prints is copied to O_DIR/serial-session.log. Exit status 1 if an
expect timed out. The socket is read continuously (QEMU stalls the guest UART otherwise).

Login (milestone 4): if the console shows a "login:" prompt instead of a shell prompt, the
script logs in first, by default as root with password "root" (the image's defaults).
K36_LOGIN=USER:PASSWORD picks another account; K36_LOGIN=none starts the script at the
login prompt (for testing login itself).
QEMU_MEM=256M sets the guest's memory (default 512M).
"""
import os, re, socket, subprocess, sys, threading, time

def unescape(s):
    return s.encode().decode('unicode_escape')

class Guest:
    def __init__(self, odir):
        self.odir = odir
        self.ser = os.path.join(odir, 'ser.sock')
        self.mon = os.path.join(odir, 'mon.sock')
        for p in (self.ser, self.mon):
            if os.path.exists(p): os.unlink(p)
        vars_fd = os.path.join(odir, 'OVMF_VARS.fd')
        if not os.path.exists(vars_fd):
            subprocess.run(['cp', '/usr/share/OVMF/OVMF_VARS_4M.fd', vars_fd], check=True)
        cmd = ['qemu-system-x86_64', '-machine', 'q35', '-cpu', 'qemu64,+x2apic,+rdrand', '-m', os.environ.get('QEMU_MEM', '512M'),
               '-drive', 'if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd',
               '-drive', 'if=pflash,format=raw,file=' + vars_fd,
               '-drive', 'format=raw,file=' + os.path.join(odir, 'disk.img'), '-net', 'none', '-no-reboot',
               '-drive', 'format=raw,file=' + os.path.join(odir, 'k36fs.img'),
               '-display', 'none', '-serial', 'unix:%s,server=on,wait=off' % self.ser,
               '-monitor', 'unix:%s,server=on,wait=off' % self.mon]
        self.qemu = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        for _ in range(100):
            if os.path.exists(self.ser): break
            time.sleep(0.1)
        self.sock = socket.socket(socket.AF_UNIX)
        for _ in range(50):
            try:
                self.sock.connect(self.ser)
                break
            except OSError:
                time.sleep(0.1)
        self.buf = b''
        self.mark = 0
        self.lock = threading.Lock()
        self.log = open(os.path.join(odir, 'serial-session.log'), 'wb')
        threading.Thread(target=self._reader, daemon=True).start()

    def _reader(self):
        while True:
            try:
                d = self.sock.recv(65536)
            except OSError:
                return
            if not d: return
            with self.lock:
                self.buf += d
            self.log.write(d)
            self.log.flush()

    def text(self):
        with self.lock:
            return self.buf.decode('latin-1')

    def expect(self, pattern, timeout=None):
        timeout = timeout or float(os.environ.get("K36_TIMEOUT", "120"))
        rx = re.compile(pattern)
        end = time.time() + timeout
        while time.time() < end:
            t = self.text()
            m = rx.search(t, self.mark)
            if m:
                self.mark = m.end()
                return True
            if self.qemu.poll() is not None: break
            time.sleep(0.05)
        return False

    def type(self, s):
        # slowly: the guest UART has a small receive FIFO
        for ch in s.encode('latin-1'):
            self.sock.send(bytes([ch]))
            time.sleep(0.002)

    def send(self, s):
        self.type(s + '\r')

    def monitor(self, cmd):
        m = socket.socket(socket.AF_UNIX)
        m.connect(self.mon)
        m.send((cmd + '\n').encode())
        time.sleep(0.3)
        m.close()

    def quit(self):
        try:
            self.monitor('quit')
        except OSError:
            pass
        try:
            self.qemu.wait(timeout=10)
        except subprocess.TimeoutExpired:
            self.qemu.kill()

def main():
    odir = sys.argv[1]
    lines = open(sys.argv[2]).read().splitlines() if len(sys.argv) > 2 else sys.stdin.read().splitlines()
    g = Guest(odir)
    ok = g.expect(r'[#$] $|login: $', 120) or g.expect(r'[#$] |login: ', 5)
    login = os.environ.get('K36_LOGIN', 'root:root')
    if ok and re.search(r'login: ?$', g.text()) and login != 'none':
        user, _, pw = login.partition(':')
        g.send(user)
        ok = g.expect(r'Password: ', 30)
        if ok:
            g.send(pw)
            ok = g.expect(r'[#$] $', 60) or g.expect(r'[#$] ', 5)
        if not ok: print('k36serial: automatic login as %s failed' % user, file=sys.stderr)
    status = 0 if ok else 1
    if not ok: print('k36serial: no shell prompt', file=sys.stderr)
    for line in lines:
        if not ok: break
        if not line.strip() or line.startswith('#'): continue
        verb, _, arg = line.partition(' ')
        if verb == 'send': g.send(unescape(arg))
        elif verb == 'type': g.type(unescape(arg))
        elif verb == 'expect':
            if not g.expect(arg):
                print('k36serial: timed out waiting for %r' % arg, file=sys.stderr)
                status = 1
                break
        elif verb == 'sleep': time.sleep(float(arg))
        elif verb == 'key': g.monitor('sendkey ' + arg)
        elif verb == 'quit': break
    time.sleep(0.5)
    g.quit()
    sys.exit(status)

if __name__ == '__main__':
    main()
