#!/usr/bin/env python3
"""Boot kern36 in QEMU with the serial port on a unix socket and drive it from Python.

Used by the I/O tests (kernel/tests/io/run_tests.sh) for everything that needs typing:
the terminal's canonical and raw modes over serial, the PS/2 keyboard path through the
QEMU monitor's `sendkey`, and the kernel shell fallback.

    q = Qemu(build_dir)          # expects disk.img, k36fs.img, OVMF_VARS.fd there
    q.expect("kern36:/> ")       # wait for text on serial (regex or plain string)
    q.send("ls /dev\\r")          # type over serial
    q.sendkey("ctrl-c")          # press keys on the emulated PS/2 keyboard
    q.quit()

The socket is read continuously by a thread: QEMU writes serial output a byte at a time,
and an unread socket stalls the guest's UART.
"""
import os, re, socket, subprocess, sys, threading, time

OVMF_CODE = "/usr/share/OVMF/OVMF_CODE_4M.fd"


class Qemu:
    def __init__(self, build, mem="512M", extra=(), log=None, disk_bus="ahci"):
        self.build = build
        self.ser_path = os.path.join(build, "ser.sock")
        self.mon_path = os.path.join(build, "mon.sock")
        for p in (self.ser_path, self.mon_path):
            if os.path.exists(p):
                os.unlink(p)
        vars_fd = os.path.join(build, "OVMF_VARS.fd")
        if not os.path.exists(vars_fd):
            import shutil
            shutil.copy("/usr/share/OVMF/OVMF_VARS_4M.fd", vars_fd)
        fsimg = os.path.join(build, "k36fs.img")
        if disk_bus == "nvme":
            fs = ["-drive", f"if=none,id=k36fs,format=raw,file={fsimg}",
                  "-device", "nvme,drive=k36fs,serial=k360"]
        else:
            fs = ["-drive", f"format=raw,file={fsimg}"]
        cmd = ["qemu-system-x86_64", "-machine", "q35", "-cpu", "qemu64,+x2apic", "-m", mem,
               "-drive", f"if=pflash,format=raw,readonly=on,file={OVMF_CODE}",
               "-drive", f"if=pflash,format=raw,file={os.path.join(build, 'OVMF_VARS.fd')}",
               "-drive", f"format=raw,file={os.path.join(build, 'disk.img')}",
               "-net", "none", "-no-reboot", "-display", "none",
               "-serial", f"unix:{self.ser_path},server=on,wait=on",
               "-monitor", f"unix:{self.mon_path},server=on,wait=off",
               "-debugcon", f"file:{os.path.join(build, 'debugcon.log')}"] + fs + list(extra)
        self.proc = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                                     stderr=subprocess.PIPE)
        self.sock = self._connect(self.ser_path)
        self.buf = b""
        self.pos = 0                       # expect() consumes up to here
        self.lock = threading.Condition()
        self.log = open(log, "wb") if log else None
        self.alive = True
        threading.Thread(target=self._reader, daemon=True).start()
        self.mon = self._connect(self.mon_path)
        self.mon.settimeout(0.2)

    def _connect(self, path):
        for _ in range(200):
            try:
                s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                s.connect(path)
                return s
            except OSError:
                if self.proc.poll() is not None:
                    raise RuntimeError("qemu exited: " + self.proc.stderr.read().decode())
                time.sleep(0.05)
        raise RuntimeError("cannot connect to " + path)

    def _reader(self):
        while True:
            try:
                d = self.sock.recv(65536)
            except OSError:
                d = b""
            with self.lock:
                if not d:
                    self.alive = False
                    self.lock.notify_all()
                    return
                self.buf += d
                if self.log:
                    self.log.write(d)
                    self.log.flush()
                self.lock.notify_all()

    def text(self):
        with self.lock:
            return self.buf.decode("latin-1")

    def expect(self, pattern, timeout=30, regex=False):
        """Wait until pattern appears after the last match; return the text up to its end."""
        deadline = time.time() + timeout
        with self.lock:
            while True:
                hay = self.buf[self.pos:].decode("latin-1")
                if regex:
                    m = re.search(pattern, hay)
                    idx = (m.start(), m.end()) if m else None
                else:
                    i = hay.find(pattern)
                    idx = (i, i + len(pattern)) if i >= 0 else None
                if idx:
                    out = hay[:idx[1]]
                    self.pos += len(hay[:idx[1]].encode("latin-1"))
                    return out
                left = deadline - time.time()
                if left <= 0 or not self.alive:
                    tail = hay[-2000:]
                    raise TimeoutError(f"timeout waiting for {pattern!r}; recent output:\n{tail}")
                self.lock.wait(min(left, 0.5))

    def skip(self):
        """Forget everything received so far (the next expect starts after it)."""
        with self.lock:
            self.pos = len(self.buf)

    def ksh(self, cmd, prompt="> ", timeout=30):
        """Run one kernel-shell command over serial; return its output text."""
        self.send(cmd)
        time.sleep(0.05 + len(cmd) * 0.002)
        self.skip()
        self.send("\r")
        self.expect("\n", timeout)
        out = self.expect(prompt, timeout)
        return out

    def send(self, s, delay=0.0):
        if isinstance(s, str):
            s = s.encode("latin-1")
        if delay:
            for b in s:
                self.sock.sendall(bytes([b]))
                time.sleep(delay)
        else:
            self.sock.sendall(s)

    def monitor(self, cmd):
        self.mon.sendall((cmd + "\n").encode())
        time.sleep(0.05)
        out = b""
        try:
            while True:
                d = self.mon.recv(65536)
                if not d:
                    break
                out += d
        except socket.timeout:
            pass
        return out.decode("latin-1", "replace")

    def sendkey(self, key, hold_ms=None):
        self.monitor(f"sendkey {key}" + (f" {hold_ms}" if hold_ms else ""))
        time.sleep(0.03)

    def type_keys(self, text):
        """Type text on the PS/2 keyboard via sendkey (letters, digits, space, a few marks)."""
        names = {" ": "spc", "\n": "ret", "-": "minus", ".": "dot", "/": "slash", "=": "equal",
                 ",": "comma", ";": "semicolon", "_": "shift-minus", ">": "shift-dot",
                 "|": "shift-backslash", "'": "apostrophe", "*": "shift-8", "\t": "tab",
                 "!": "shift-1", "?": "shift-slash", ":": "shift-semicolon", "<": "shift-comma"}
        for ch in text:
            if ch in names:
                k = names[ch]
            elif ch.isupper():
                k = "shift-" + ch.lower()
            else:
                k = ch
            self.sendkey(k)

    def quit(self):
        try:
            self.monitor("quit")
        except OSError:
            pass
        try:
            self.proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            self.proc.kill()
        if self.log:
            self.log.close()


if __name__ == "__main__":
    # Manual use: python3 qemu_drive.py BUILD_DIR  -> boots and echoes serial for 20 s
    q = Qemu(sys.argv[1])
    time.sleep(float(sys.argv[2]) if len(sys.argv) > 2 else 20)
    print(q.text())
    q.quit()
