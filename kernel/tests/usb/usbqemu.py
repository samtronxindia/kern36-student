#!/usr/bin/env python3
"""usbqemu.py - boot kern36 in QEMU with USB devices and drive it (host-side test helper).

Used by run_usb_tests.py; also usable by hand:

    python3 kernel/tests/usb/usbqemu.py O_DIR [--xhci qemu-xhci|nec-usb-xhci] [--no-ps2]
            [--cmdline "usb=poll"] [--dev usb-kbd ...]    # boots, logs in, gives a REPL

The serial console is a unix socket (O_DIR/usb-ser.sock), the monitor another
(O_DIR/usb-mon.sock). Everything the guest prints is in O_DIR/usb-serial.log.
"""
import os, re, socket, subprocess, sys, threading, time

OVMF_CODE = '/usr/share/OVMF/OVMF_CODE_4M.fd'
OVMF_VARS = '/usr/share/OVMF/OVMF_VARS_4M.fd'


class Guest:
    def __init__(self, odir, xhci='qemu-xhci', xhci_opts='', no_ps2=False, devices=(), drives=(),
                 root_disk=True, extra=(), mem='512M', tag='usb', log_name=None, disk=None):
        self.odir = odir
        self.ser_path = os.path.join(odir, tag + '-ser.sock')
        self.mon_path = os.path.join(odir, tag + '-mon.sock')
        for p in (self.ser_path, self.mon_path):
            if os.path.exists(p):
                os.unlink(p)
        vars_fd = os.path.join(odir, tag + '-OVMF_VARS.fd')
        subprocess.run(['cp', OVMF_VARS, vars_fd], check=True)
        machine = 'q35' + (',i8042=off' if no_ps2 else '')
        cmd = ['qemu-system-x86_64', '-machine', machine, '-cpu', 'qemu64,+x2apic', '-m', mem,
               '-drive', 'if=pflash,format=raw,readonly=on,file=' + OVMF_CODE,
               '-drive', 'if=pflash,format=raw,file=' + vars_fd,
               '-drive', 'format=raw,file=' + (disk or os.path.join(odir, 'disk.img')),
               '-net', 'none', '-no-reboot', '-display', 'none',
               '-serial', 'unix:%s,server=on,wait=off' % self.ser_path,
               '-monitor', 'unix:%s,server=on,wait=off' % self.mon_path]
        if root_disk:
            cmd += ['-drive', 'format=raw,file=' + os.path.join(odir, 'k36fs.img')]
        if xhci:
            cmd += ['-device', '%s,id=xhci%s' % (xhci, (',' + xhci_opts) if xhci_opts else '')]
        for i, spec in enumerate(drives):
            if isinstance(spec, str):      # a full -drive specification
                cmd += ['-drive', spec]
            else:
                path, opts = spec
                cmd += ['-drive', 'if=none,id=ud%d,format=raw,file=%s%s' % (i, path, opts)]
        for d in devices:
            cmd += ['-device', d]
        cmd += list(extra)
        self.cmd = cmd
        self.qemu = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        for _ in range(100):
            if os.path.exists(self.ser_path) and os.path.exists(self.mon_path):
                break
            time.sleep(0.1)
        try:
            self.sock = self._connect(self.ser_path)
        except RuntimeError:
            self.qemu.kill()
            raise RuntimeError('QEMU did not start: ' + self.qemu.stderr.read().decode()[-1000:] +
                               '\ncommand: ' + ' '.join(cmd))
        self.mon = self._connect(self.mon_path)
        self.mon.settimeout(5)
        self.buf = b''
        self.mark = 0
        self.lock = threading.Lock()
        self.log = open(os.path.join(odir, log_name or (tag + '-serial.log')), 'wb')
        threading.Thread(target=self._reader, daemon=True).start()
        self._mon_read()  # banner

    @staticmethod
    def _connect(path):
        s = socket.socket(socket.AF_UNIX)
        for _ in range(100):
            try:
                s.connect(path)
                return s
            except OSError:
                time.sleep(0.1)
        raise RuntimeError('cannot connect to ' + path)

    def _reader(self):
        while True:
            try:
                d = self.sock.recv(65536)
            except OSError:
                return
            if not d:
                return
            with self.lock:
                self.buf += d
            self.log.write(d)
            self.log.flush()

    def _mon_read(self):
        data = b''
        end = time.time() + 5
        while time.time() < end:
            try:
                d = self.mon.recv(65536)
            except socket.timeout:
                break
            if not d:
                break
            data += d
            if data.rstrip().endswith(b'(qemu)'):
                break
        return data.decode('latin-1')

    def hmp(self, line):
        self.mon.sendall(line.encode() + b'\n')
        out = self._mon_read()
        return out

    def text(self):
        with self.lock:
            return self.buf.decode('latin-1')

    def expect(self, pattern, timeout=60):
        rx = re.compile(pattern)
        end = time.time() + timeout
        while time.time() < end:
            t = self.text()
            m = rx.search(t, self.mark)
            if m:
                self.mark = m.end()
                return m
            if self.qemu.poll() is not None:
                break
            time.sleep(0.05)
        raise TimeoutError('timeout waiting for %r; tail:\n%s' % (pattern, self.text()[-1500:]))

    def seen(self, pattern):
        return re.search(pattern, self.text()) is not None

    def serial_send(self, s):
        self.sock.sendall(s.encode('latin-1'))

    # --- keys through the monitor (they go to the USB keyboard when one exists) ---
    KEYMAP = {' ': 'spc', '\n': 'ret', '-': 'minus', '=': 'equal', '/': 'slash', '.': 'dot',
              ',': 'comma', ';': 'semicolon', "'": 'apostrophe', '[': 'bracket_left',
              ']': 'bracket_right', '\\': 'backslash', '`': 'grave_accent', '\t': 'tab'}
    SHIFTED = {'!': '1', '@': '2', '#': '3', '$': '4', '%': '5', '^': '6', '&': '7', '*': '8',
               '(': '9', ')': '0', '_': 'minus', '+': 'equal', '?': 'slash', '>': 'dot',
               '<': 'comma', ':': 'semicolon', '"': 'apostrophe', '{': 'bracket_left',
               '}': 'bracket_right', '|': 'backslash', '~': 'grave_accent'}

    def key(self, name, hold_ms=None):
        self.hmp('sendkey %s%s' % (name, (' %d' % hold_ms) if hold_ms else ''))

    def type(self, text, delay=0.03):
        for ch in text:
            if ch.isalpha() and ch.isupper():
                k = 'shift-' + ch.lower()
            elif ch.isalnum():
                k = ch
            elif ch in self.KEYMAP:
                k = self.KEYMAP[ch]
            elif ch in self.SHIFTED:
                k = 'shift-' + self.KEYMAP.get(self.SHIFTED[ch], self.SHIFTED[ch])
            else:
                raise ValueError('cannot type %r' % ch)
            self.key(k)
            time.sleep(delay)

    def kinfo_dma(self):
        """Run lsusb -s (resource counts) in the guest shell; returns dict."""
        self.serial_send('lsusb -s\n')
        m = self.expect(r'dma_pages (\d+) devices (\d+) usbd (\d+)', 20)
        return {'dma_pages': int(m.group(1)), 'devices': int(m.group(2))}

    def login(self, timeout=90, via_serial=True):
        self.expect(r'login:', timeout)
        if via_serial:
            self.serial_send('root\n')
            self.expect(r'[Pp]assword:', 20)
            self.serial_send('root\n')
        self.expect(r'[#$] $', 30)

    def shell(self, cmd, pattern=r'\n[^\n]*[#$] $', timeout=60):
        """Send a command over serial and wait for the next prompt; return the output."""
        start = len(self.text())
        self.serial_send(cmd + '\n')
        self.expect(pattern, timeout)
        return self.text()[start:]

    def quit(self):
        try:
            self.hmp('quit')
        except OSError:
            pass
        try:
            self.qemu.wait(10)
        except subprocess.TimeoutExpired:
            self.qemu.kill()
        self.log.close()


if __name__ == '__main__':
    import argparse, code
    ap = argparse.ArgumentParser()
    ap.add_argument('odir')
    ap.add_argument('--xhci', default='qemu-xhci')
    ap.add_argument('--no-ps2', action='store_true')
    ap.add_argument('--dev', action='append', default=[])
    a = ap.parse_args()
    g = Guest(a.odir, xhci=a.xhci, no_ps2=a.no_ps2, devices=a.dev)
    code.interact(local={'g': g})
