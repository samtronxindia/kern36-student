#!/usr/bin/env python3
"""k36net.py - boot kern36 in QEMU with a network card and drive its shell over serial.

Library for the network tests (run_net_tests.py, peer_tests.py):

    g = Guest(odir, net=['-netdev', 'user,id=n0', '-device', 'e1000,netdev=n0'])
    g.login()                      # waits for the login prompt, logs in as root
    rc, out = g.run('ping -c 1 10.0.2.2', timeout=30)
    g.monitor('set_link n0 off')
    g.quit()

odir must contain disk.img (kernel + loader; its kern36.cfg carries the command line) and
k36fs.img. Every guest gets its own OVMF variable store, serial and monitor sockets in a
private run directory, so several guests can run at once. The whole console transcript is in
<rundir>/console.log."""
import os, re, shutil, socket, subprocess, tempfile, threading, time

OVMF_CODE = '/usr/share/OVMF/OVMF_CODE_4M.fd'
OVMF_VARS = '/usr/share/OVMF/OVMF_VARS_4M.fd'


class Guest:
    def __init__(self, odir, net=None, mem='512M', extra=None, disk=None, fsimg=None, name='g'):
        self.dir = tempfile.mkdtemp(prefix='k36net-%s-' % name, dir=odir)
        self.ser = os.path.join(self.dir, 'ser.sock')
        self.mon = os.path.join(self.dir, 'mon.sock')
        vars_fd = os.path.join(self.dir, 'vars.fd')
        shutil.copy(OVMF_VARS, vars_fd)
        disk = disk or os.path.join(odir, 'disk.img')
        fsimg = fsimg or os.path.join(odir, 'k36fs.img')
        # A private copy of the root disk: tests write to it, and parallel guests must not
        # share one image.
        self.fsimg = os.path.join(self.dir, 'k36fs.img')
        shutil.copy(fsimg, self.fsimg)
        cmd = ['qemu-system-x86_64', '-machine', 'q35', '-cpu', 'qemu64,+x2apic', '-m', mem,
               '-drive', 'if=pflash,format=raw,readonly=on,file=' + OVMF_CODE,
               '-drive', 'if=pflash,format=raw,file=' + vars_fd,
               '-drive', 'format=raw,file=' + disk + ',snapshot=on',
               '-drive', 'format=raw,file=' + self.fsimg,
               '-no-reboot', '-display', 'none',
               '-serial', 'unix:%s,server=on,wait=off' % self.ser,
               '-monitor', 'unix:%s,server=on,wait=off' % self.mon]
        cmd += net if net is not None else ['-net', 'none']
        cmd += extra or []
        self.cmd = cmd
        self.qemu = subprocess.Popen(cmd, stdout=subprocess.DEVNULL,
                                     stderr=open(os.path.join(self.dir, 'qemu.err'), 'wb'))
        for _ in range(200):
            if os.path.exists(self.ser): break
            time.sleep(0.05)
        self.sock = socket.socket(socket.AF_UNIX)
        for _ in range(100):
            try:
                self.sock.connect(self.ser)
                break
            except OSError:
                time.sleep(0.05)
        self.buf = b''
        self.mark = 0
        self.lock = threading.Lock()
        self.log = open(os.path.join(self.dir, 'console.log'), 'wb')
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

    def alive(self):
        return self.qemu.poll() is None

    def expect(self, pattern, timeout=60):
        rx = re.compile(pattern)
        end = time.time() + timeout
        while time.time() < end:
            m = rx.search(self.text(), self.mark)
            if m:
                self.mark = m.end()
                return m
            if not self.alive(): break
            time.sleep(0.02)
        return None

    def type(self, s):
        for ch in s.encode('latin-1'):     # slowly: the guest UART FIFO is small
            self.sock.send(bytes([ch]))
            time.sleep(0.0015)

    def send(self, s):
        self.type(s + '\r')

    def login(self, user='root', pw='root', timeout=120):
        if not self.expect(r'login: ', timeout):
            raise RuntimeError('no login prompt; console in ' + self.dir)
        self.send(user)
        if not self.expect(r'Password: ', 30): raise RuntimeError('no password prompt')
        self.send(pw)
        if not self.expect(r'[#$] ', 60): raise RuntimeError('no shell prompt after login')
        time.sleep(0.3)

    def run(self, cmd, timeout=60):
        """Run a shell command; returns (exit status or None on timeout, output)."""
        start = len(self.text())
        self.mark = start
        self.send(cmd + '; echo "@@RC=$?@@"')
        m = self.expect(r'@@RC=(\d+)@@', timeout)
        out = self.text()[start:m.start() if m else len(self.text())]
        # drop the echoed command line
        nl = out.find('\n')
        out = out[nl + 1:] if nl >= 0 else ''
        if m:
            self.expect(r'[#$] ', 10)
        return (int(m.group(1)) if m else None), out.replace('\r', '')

    def monitor(self, cmd):
        m = socket.socket(socket.AF_UNIX)
        m.connect(self.mon)
        m.settimeout(5)
        m.send((cmd + '\n').encode())
        time.sleep(0.3)
        try:
            data = m.recv(65536)
        except OSError:
            data = b''
        m.close()
        return data.decode('latin-1')

    def panicked(self):
        return 'panic' in self.text().lower() or 'kernel panic' in self.text()

    def quit(self):
        try:
            self.monitor('quit')
        except OSError:
            pass
        try:
            self.qemu.wait(timeout=10)
        except subprocess.TimeoutExpired:
            self.qemu.kill()

    def cleanup(self):
        """Remove the run directory (keep it if a test failed)."""
        shutil.rmtree(self.dir, ignore_errors=True)


def make_disk(odir, cmdline, name='disk'):
    """A copy of odir/disk.img whose \\kern36.cfg holds `cmdline` (the kernel command line).
    Returns its path (inside odir, removed by the caller or left for the next run)."""
    src = os.path.join(odir, 'disk.img')
    dst = os.path.join(odir, 'net-%s.img' % name)
    shutil.copy(src, dst)
    cfg = os.path.join(odir, 'net-%s.cfg' % name)
    with open(cfg, 'w') as f:
        f.write(cmdline + '\n')
    subprocess.run(['mcopy', '-o', '-i', dst, cfg, '::/kern36.cfg'], check=True)
    return dst


def free_port():
    s = socket.socket()
    s.bind(('127.0.0.1', 0))
    p = s.getsockname()[1]
    s.close()
    return p
