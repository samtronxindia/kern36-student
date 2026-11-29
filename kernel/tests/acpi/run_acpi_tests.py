#!/usr/bin/env python3
"""run_acpi_tests.py - QEMU tests of kern36's ACPI code (ACPICA, kernel/acpi/, docs/acpi.md).

    make O=/tmp/x image fsimage          # the images to test (any O= dir)
    python3 kernel/tests/acpi/run_acpi_tests.py /tmp/x [SCENARIO...] [-j N] [--keep]
    kernel/tests/acpi/run_all.sh /tmp/x        # build images, EC host test, every scenario

Every scenario boots a private copy of O/disk.img (with its own kern36.cfg command line)
and O/k36fs.img in QEMU with OVMF, on the serial port, and checks the console:

  q35         q35, 512M, test SSDT (fake battery/AC/lid/thermal/EC), e1000 NICs on the root
              bus, behind a pci-bridge and behind a pcie-root-port, xHCI; acpitest=irq
              routes and interrupts every NIC; logs in, runs acpi/lsacpi (whose _BST calls
              make the SSDT send Notify()s), then QEMU's system_powerdown must make init
              shut down cleanly (S5 through ACPICA), and fsck.k36fs must find the root clean
  pc          the same on -machine pc (i440fx/PIIX4: link devices LNKA-LNKD)
  mem256, mem4g   q35 with 256M / 4G: ACPICA comes up, `poweroff` works, fsck clean
  reboot      `reboot`: reset through the FADT reset register (QEMU exits: -no-reboot)
  storm       acpitest=storm: a level interrupt nobody acknowledges is masked, not a hang
  debug       acpi=debug: per-device _PRT lines, route check against QEMU's PIRQ wiring
  pcdebug     acpi=debug on pc; PCI hot-plug (QEMU device_add) -> SCI -> GPE _E01 method on
              acpid -> Notify(Sxx, 1) seen by the kernel's notify handler
  e1000       the network driver's INTx through irq_register_pci (root bus + pci-bridge)
  ec          acpitest=ec: the simulated EC (kernel/acpi/ec_sim.c) behind the SSDT's EC0:
              _REG, EC reads/writes from AML, _Q20 at boot, _Q21 injected at run time
  ecpower     acpitest=ecpower: _Q22 -> Notify(PWRB, 0x80), the control-method power button
              -> init -> S5; fsck clean
  s5fail      acpitest=s5fail: ACPICA's S5 write is skipped: bounded wait, then the old
              DSDT-pattern power-off path must still power the machine off
  hang        a second SSDT (k36hang.asl) whose _INI loops forever: watchdog lines name the
              method, ACPICA's 30 s loop limit ends it, the boot completes
  off         acpi=off: old behaviour (e1000 ICH9 INTx); acpi tools report ENODATA;
              system_powerdown ignored; poweroff via the DSDT pattern
  amlfail     acpitest=amlfail: bring-up gives up right after entering ACPI mode (as on an
              AML failure): drivers, acpi tools and power-off take the fallback paths
  noaml       acpi=noaml: tables only, same as off for drivers; poweroff via the DSDT pattern

Expected routing (QEMU's own wiring, hw/i386/acpi-build.c / hw/pci-host/piix.c):
  q35: device slot s < 0x18, pin p (0=INTA) -> GSI 20 + ((s + p) mod 4); slots 0x18-0x1f
       -> GSI 16 + p.   pc: slot s, pin p -> link LNK[A+((s + p - 1) mod 4)] (IRQ 10/11).
Exit status 0 when every scenario passed. QEMU runs are short; the machine is shared, so
the default is two at a time (-j 2).
"""
import os, re, shutil, socket, subprocess, sys, threading, time
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
OVMF_CODE = '/usr/share/OVMF/OVMF_CODE_4M.fd'
OVMF_VARS = '/usr/share/OVMF/OVMF_VARS_4M.fd'


class Guest:
    def __init__(self, wd, machine, mem, devices, acpitable, log_name='serial.log'):
        self.wd = wd
        self.ser = os.path.join(wd, 's.sock')
        self.mon = os.path.join(wd, 'm.sock')
        for p in (self.ser, self.mon):
            if os.path.exists(p): os.unlink(p)
        cmd = ['qemu-system-x86_64', '-machine', machine, '-cpu', 'qemu64,+x2apic', '-m', mem,
               '-drive', 'if=pflash,format=raw,readonly=on,file=' + OVMF_CODE,
               '-drive', 'if=pflash,format=raw,file=' + os.path.join(wd, 'OVMF_VARS.fd'),
               '-drive', 'format=raw,file=' + os.path.join(wd, 'disk.img'),
               '-no-reboot', '-display', 'none', '-nic', 'none',
               '-serial', 'unix:%s,server=on,wait=off' % self.ser,
               '-monitor', 'unix:%s,server=on,wait=off' % self.mon] + devices
        if machine == 'q35': cmd += ['-drive', 'format=raw,file=' + os.path.join(wd, 'k36fs.img')]
        else: cmd += disk_args(machine, wd)
        for t in ([acpitable] if isinstance(acpitable, str) else acpitable or []):
            cmd += ['-acpitable', 'file=' + t]
        self.cmd = cmd
        self.t0 = time.time()
        self.qemu = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=open(os.path.join(wd, 'qemu.err'), 'w'))
        for _ in range(100):
            if os.path.exists(self.ser): break
            time.sleep(0.1)
        self.sock = socket.socket(socket.AF_UNIX)
        for _ in range(100):
            try:
                self.sock.connect(self.ser)
                break
            except OSError:
                time.sleep(0.1)
        self.buf = b''
        self.mark = 0
        self.lock = threading.Lock()
        self.log = open(os.path.join(wd, log_name), 'wb')
        threading.Thread(target=self._reader, daemon=True).start()

    def _reader(self):
        while True:
            try:
                d = self.sock.recv(4096)
            except OSError:
                break
            if not d: break
            with self.lock:
                self.buf += d
            self.log.write(d)
            self.log.flush()

    def text(self):
        with self.lock:
            return self.buf.decode('utf-8', 'replace')

    def expect(self, regex, timeout=120, since_mark=True):
        end = time.time() + timeout
        r = re.compile(regex)
        while time.time() < end:
            with self.lock:
                t = self.buf[self.mark if since_mark else 0:].decode('utf-8', 'replace')
            m = r.search(t)
            if m:
                with self.lock:
                    if since_mark: self.mark += len(t[:m.end()].encode('utf-8'))
                return m
            if self.qemu.poll() is not None:
                time.sleep(0.3)
                with self.lock:
                    t = self.buf[self.mark if since_mark else 0:].decode('utf-8', 'replace')
                m = r.search(t)
                if m: return m
                return None
            time.sleep(0.05)
        return None

    def send(self, line):
        self.sock.sendall(line.encode() + b'\n')

    def monitor(self, cmd):
        s = socket.socket(socket.AF_UNIX)
        s.connect(self.mon)
        s.settimeout(2)
        try:
            s.recv(4096)
        except OSError:
            pass
        s.sendall(cmd.encode() + b'\n')
        time.sleep(0.3)
        s.close()

    def wait_exit(self, timeout):
        try:
            self.qemu.wait(timeout)
            return True
        except subprocess.TimeoutExpired:
            return False

    def kill(self):
        if self.qemu.poll() is None:
            self.qemu.kill()
            self.qemu.wait()

    def login(self):
        if not self.expect(r'login: ', 180): return False
        self.send('root')
        if not self.expect(r'[Pp]assword: ?', 30): return False
        self.send('root')
        return self.expect(r'# ', 30) is not None

    def run(self, command, timeout=60):
        """Run a shell command, return its output (between unique markers)."""
        tag = 'K36END%d' % int(time.time() * 1000 % 1000000)
        self.send('%s; echo %s' % (command, tag))
        m = self.expect(r'(?s)\n(.*?)%s\r?\n' % tag, timeout)
        return m.group(1) if m else None


class Result:
    def __init__(self, name):
        self.name, self.ok, self.notes, self.fails = name, True, [], []

    def check(self, cond, what):
        if cond: self.notes.append('ok: ' + what)
        else:
            self.ok = False
            self.fails.append(what)
        return cond


def prepare(O, wd, cmdline):
    if os.path.exists(wd): shutil.rmtree(wd)
    os.makedirs(wd)
    shutil.copy(os.path.join(O, 'disk.img'), os.path.join(wd, 'disk.img'))
    shutil.copy(os.path.join(O, 'k36fs.img'), os.path.join(wd, 'k36fs.img'))
    shutil.copy(OVMF_VARS, os.path.join(wd, 'OVMF_VARS.fd'))
    cfg = os.path.join(wd, 'kern36.cfg')
    with open(cfg, 'w') as f: f.write(cmdline + '\n')
    subprocess.run(['mcopy', '-o', '-i', os.path.join(wd, 'disk.img'), cfg, '::/kern36.cfg'], check=True)


def fsck(O, wd):
    r = subprocess.run([os.path.join(O, 'host', 'fsck.k36fs'), os.path.join(wd, 'k36fs.img')],
                       capture_output=True, text=True)
    return r.returncode == 0 and 'clean' in (r.stdout + r.stderr), (r.stdout + r.stderr).strip()


def q35_expected(slot, pin):
    return 20 + (slot + pin) % 4 if slot < 0x18 else 16 + pin


def boot_checks(g, r, full=True):
    r.check(g.expect(r'acpi: ready in (\d+) ms', 120, since_mark=False) is not None if full else True,
            'ACPICA came up (acpi: ready)')
    t = g.text()
    m = re.search(r'acpi: ready in (\d+) ms', t)
    if m: r.notes.append('ACPICA bring-up %s ms' % m.group(1))
    errs = [l for l in t.splitlines() if 'ACPI Error' in l or 'ACPI Exception' in l or 'ACPI BIOS Error' in l]
    r.check(not errs, 'no ACPICA errors in the log' + ('' if not errs else ': ' + ' | '.join(errs[:3])))
    r.check('panic' not in t.lower() or 'kernel panic' not in t.lower(), 'no panic')


# ---- scenarios ------------------------------------------------------------------------------

def disk_args(machine, wd):
    """q35 has an AHCI controller (the k36fs disk is its second port); the i440fx 'pc'
    machine has only PIIX IDE, which kern36 has no driver for: add an AHCI controller."""
    if machine == 'q35': return []
    return ['-device', 'ahci,id=ahci0,addr=0x8',
            '-drive', 'if=none,id=k36root,format=raw,file=' + os.path.join(wd, 'k36fs.img'),
            '-device', 'ide-hd,drive=k36root,bus=ahci0.0']


E1000_DEVS = ['-device', 'e1000,addr=0x3,mac=52:54:00:00:00:03',
              '-device', 'pci-bridge,id=br1,chassis_nr=1,addr=0x5',
              '-device', 'e1000,bus=br1,addr=0x3,mac=52:54:00:00:01:03']


def nic_devices(machine):
    d = ['-device', 'e1000,addr=0x3,mac=52:54:00:00:00:03',
         '-device', 'e1000,addr=0x9,mac=52:54:00:00:00:09',
         '-device', 'pci-bridge,id=br1,chassis_nr=1,addr=0x5',
         '-device', 'e1000,bus=br1,addr=0x3,mac=52:54:00:00:01:03',
         '-device', 'qemu-xhci,addr=0x4']
    if machine == 'q35':
        d += ['-device', 'pcie-root-port,id=rp1,chassis=2,addr=0x6',
              '-device', 'e1000e,bus=rp1,mac=52:54:00:00:02:00']
    else:
        d += ['-device', 'piix3-usb-uhci,addr=0x7'] if False else []
    return d


def full_scenario(O, base, aml, machine):
    name = machine
    r = Result(name)
    wd = os.path.join(base, name)
    prepare(O, wd, 'acpitest=irq net=off')
    g = Guest(wd, machine, '512M', nic_devices(machine), aml)
    try:
        boot_checks(g, r)
        r.check(g.expect(r'acpitest: irq done', 120, since_mark=False) is not None, 'irq test finished')
        t = g.text()
        # interrupt delivery through irq_register_pci for every NIC
        res = re.findall(r'acpitest: irq (\S+) GSI (\d+) vector \S+: (\d)/5 (PASS|FAIL)', t)
        r.check(len(res) >= (4 if machine == 'q35' else 3), 'irq test ran on all NICs (%d)' % len(res))
        for slot, gsi, n, v in res:
            r.check(v == 'PASS', 'interrupts delivered for %s on GSI %s (%s/5)' % (slot, gsi, n))
        routes = dict((m[0], (int(m[1]), m[2])) for m in re.findall(r'acpi: route (\S+ INT[A-D]) -> GSI (\d+) \((\w+), active-(\w+)\)', t))
        r.notes.append('routes: ' + ', '.join('%s=%s' % (k, v[0]) for k, v in sorted(routes.items())))
        if machine == 'q35':
            r.check(routes.get('00:03.0 INTA', (0,))[0] == q35_expected(3, 0), 'q35 00:03.0 INTA -> GSI %d' % q35_expected(3, 0))
            r.check(routes.get('00:09.0 INTA', (0,))[0] == q35_expected(9, 0), 'q35 00:09.0 INTA -> GSI %d' % q35_expected(9, 0))
            # behind pci-bridge at slot 5: device 3 INTA swizzles to INTD at slot 5
            bridged = [k for k in routes if k.endswith('03.0 INTA') and not k.startswith('00:')]
            r.check(bridged and routes[bridged[0]][0] == q35_expected(5, 3), 'q35 behind pci-bridge -> GSI %d (swizzle)' % q35_expected(5, 3))
            rp = [k for k in routes if k.endswith(':00.0 INTA') and not k.startswith('00:')]
            r.check(rp and routes[rp[0]][0] == q35_expected(6, 0), 'q35 behind pcie-root-port -> GSI %d' % q35_expected(6, 0))
        else:
            # PIIX: links with IRQs 10/11 programmed by the firmware; check the link name
            lk = dict(re.findall(r'acpi: route (\S+ INT[A-D]) -> GSI \d+ \(\w+, active-\w+\) via \\_SB_\.(LNK[A-D])', t))
            for slot, label in ((3, '00:03.0 INTA'), (9, '00:09.0 INTA')):
                exp = 'LNK' + 'ABCD'[(slot + 0 - 1) % 4]
                r.check(lk.get(label) == exp, 'pc %s via %s' % (label, exp))
            bridged = [k for k in lk if k.endswith('03.0 INTA') and not k.startswith('00:')]
            exp = 'LNK' + 'ABCD'[(5 + 3 - 1) % 4]
            r.check(bridged and lk[bridged[0]] == exp, 'pc behind pci-bridge via %s (swizzle)' % exp)
        r.check(re.search(r'acpi: battery \\_SB_\.BAT0: present rechargeable', t) is not None, 'battery found (SSDT)')
        r.check(re.search(r'acpi: AC adapter \\_SB_\.ADP1: on-line', t) is not None, 'AC adapter found')
        r.check(re.search(r'acpi: thermal zone \\_TZ_\.TZ0_?: 37\.0 C', t) is not None, 'thermal zone 37.0 C')
        r.check(re.search(r'acpi: lid \\_SB_\.LID0 open', t) is not None, 'lid open')
        r.check(re.search(r'EC .*does not respond \(status 0xFF\)', t) is not None, 'absent EC detected, not used')
        if not r.check(g.login(), 'login'): return r
        out = g.run('acpi -V') or ''
        r.notes.append('acpi -V: ' + out.strip().replace('\r', '').replace('\n', ' | '))
        r.check(re.search(r'Battery 0: (Charging|Discharging|Full), \d+%', out) is not None, 'acpi shows the battery')
        r.check('Adapter 0: on-line' in out or 'Adapter 0: off-line' in out, 'acpi shows the adapter')
        r.check('Thermal 0: ok, 37.0 degrees C' in out, 'acpi shows the thermal zone')
        r.check('design capacity 5200 mWh' in out, 'acpi -i shows _BIX data')
        for _ in range(6): g.run('acpi -b >/dev/null')
        # concurrent readers: AML Sleep() in _BST releases the interpreter, so the AML mutex
        # BMTX and ACPICA's own mutexes are contended by sleeping processes (and acpid)
        out = g.run('for i in 1 2 3 4; do acpi -b > /tmp/acpi.$i & done; wait; cat /tmp/acpi.1 /tmp/acpi.2 /tmp/acpi.3 /tmp/acpi.4', 120) or ''
        r.check(out.count('Battery 0:') == 4, 'four concurrent acpi readers all answered')
        time.sleep(1)
        t = g.text()
        r.check(re.search(r'acpi: AC adapter ADP1 (on|off)-line', t) is not None, 'AML Notify(ADP1) reached the AC handler via acpid')

        out = g.run('lsacpi') or ''
        r.check('PNP0C0A' in out and 'battery' in out and ('PNP0A08' in out or 'PNP0A03' in out),
                'lsacpi lists the battery and root bridge')
        out = g.run('lsacpi -r') or ''
        r.check('INTA' in out, 'lsacpi -r shows routes')
        out = g.run('lsacpi -i') or ''
        r.notes.append('lsacpi -i: ' + out.strip().replace('\r', '').replace('\n', ' | '))
        r.check('acpi-sci' in out, 'lsacpi -i shows the SCI line')
        out = g.run('acpi -s') or ''
        r.check('mode full' in out and 'acpid_pid' in out, 'acpi -s status')
        m = re.search(r'battery_notifies (\d+)', out)
        r.check(m and int(m.group(1)) > 0, 'AML Notify(BAT0) reached the battery handler (%s)' % (m.group(0) if m else '?'))
        g.run('sync')
        # the power button
        g.monitor('system_powerdown')
        r.check(g.expect(r'acpi: power button \(fixed feature\): asking init', 30) is not None, 'power button -> init')
        r.check(g.expect(r'going down for power off', 30) is not None, 'init shuts down')
        r.check(g.expect(r'acpi: entering S5', 60) is not None, 'S5 through ACPICA')
        r.check(g.wait_exit(30), 'machine powered off (QEMU exited)')
        ok, msg = fsck(O, wd)
        r.check(ok, 'fsck.k36fs clean after power button shutdown (%s)' % msg.splitlines()[-1] if msg else '')
    finally:
        g.kill()
    return r


def simple_scenario(O, base, aml, name, machine='q35', mem='512M', cmdline='', action='poweroff', full=True,
                    devices=(), hotplug=False, e1000=None):
    r = Result(name)
    wd = os.path.join(base, name)
    prepare(O, wd, cmdline)
    g = Guest(wd, machine, mem, list(devices), aml)
    try:
        if full: boot_checks(g, r)
        if not r.check(g.login(), 'login'): return r
        t = g.text()
        if cmdline.startswith('acpi=off'):
            r.check('acpi: acpi=off' in t and 'ACPI: ' not in t, 'no ACPICA with acpi=off')
            extra = [l for l in t.splitlines() if l.startswith('acpi: ') and not l.startswith('acpi: RSDP ')
                     and not l.startswith('acpi: acpi=off') and 'ACPI is not available' not in l]
            r.check(not extra, 'no other ACPI log lines than before the import%s' % ((': %s' % extra[:3]) if extra else ''))
            out = g.run('acpi') or ''
            r.check('ACPI is not available' in out, 'acpi tool reports ENODATA')
        if 'amlfail' in cmdline:
            r.check('acpi: acpitest=amlfail: AML services disabled' in t, 'fell back to tables mode after ACPI mode was on')
            out = g.run('acpi -s; lsacpi') or ''
            r.check('mode tables' in out and 'ACPI is not available' in out, 'acpi -s: mode tables; lsacpi ENODATA')
        if 'noaml' in cmdline:
            r.check('acpi=noaml: tables only' in t, 'tables-only mode')
            out = g.run('lsacpi') or ''
            r.check('ACPI is not available' in out, 'lsacpi reports ENODATA')
        if e1000 == 'acpi':
            ok = re.findall(r'e1000: (eth\d): INTx pin A, ACPI _PRT routing', t)
            r.check(len(ok) == 2, 'e1000 INTx via irq_register_pci on both cards (%s)' % ok)
            r.check(re.search(r'acpi: route 01:03\.0 INTA -> GSI %d ' % q35_expected(5, 3), t) is not None,
                    'e1000 behind the pci-bridge routed to GSI %d (swizzle)' % q35_expected(5, 3))
            out = g.run('ping -c 1 -W 1 127.0.0.1 >/dev/null; lsacpi -i') or ''
            r.notes.append('lsacpi -i: ' + out.strip().replace('\r', '').replace('\n', ' | '))
            r.check(re.search(r'\b(20|23) \S+ level high on \d+ 0[01]:03\.0', out) is not None, 'e1000 lines are on (lsacpi -i)')
        elif e1000 == 'ich9':
            r.check(re.search(r'e1000: eth0: INTx pin A, ICH9 PIRQ routing -> IRQ 1[01]', t) is not None,
                    'e1000 INTx via the old ICH9 fallback')
            r.check('ACPI _PRT routing' not in t, 'no ACPI routing used')
        if hotplug:
            g.monitor('device_add e1000,id=hp1,bus=pci.0,addr=0x10')
            m = g.expect(r'acpi: notify (\\_SB_\.PCI0\.S\w+) 0x1', 30)
            r.check(m is not None, 'PCI hot-plug: SCI -> GPE -> AML _E01 on acpid -> Notify (%s)' % (m.group(1) if m else 'none'))
            out = g.run('acpi -s') or ''
            ms, mg = re.search(r'sci_events (\d+)', out), re.search(r'gpe_events (\d+)', out)
            r.check(ms and int(ms.group(1)) > 0 and mg and int(mg.group(1)) > 0,
                    'SCI and GPE counters (%s, %s)' % (ms.group(0) if ms else '?', mg.group(0) if mg else '?'))
        if 'debug' in cmdline and machine == 'q35':
            prt = re.findall(r'acpi: prt 00:([0-9a-f]{2})\.(\d) INT([A-D]) -> GSI (\d+)', t)
            bad = [p for p in prt if q35_expected(int(p[0], 16), ord(p[2]) - 65) != int(p[3])]
            r.check(prt and not bad, 'every _PRT route matches QEMU q35 wiring (%d devices)%s' % (len(prt), (' BAD %s' % bad) if bad else ''))
            r.notes.append('prt: ' + ' '.join('%s.%s:%s=%s' % p for p in prt))
            r.check('acpi: phase:' in t, 'debug logging on')
        g.run('sync')
        if action == 'poweroff':
            g.send('poweroff')
            r.check(g.expect(r'proc: powering off', 60) is not None, 'poweroff reaches the kernel')
            if full: r.check(g.expect(r'acpi: entering S5', 10) is not None, 'S5 through ACPICA')
            else: r.check('acpi: entering S5' not in g.text(), 'fallback power-off path (no ACPICA S5)')
            if 's5fail' in cmdline:
                r.check(g.expect(r'acpi: S5 through ACPICA did not power off', 10) is not None,
                        'ACPICA S5 failure detected within the bounded wait')
                r.check(g.expect(r'proc: ACPI power off did not work', 3) is None, 'the old DSDT-pattern path took over')
            r.check(g.wait_exit(30), 'machine powered off (QEMU exited)')
            ok, msg = fsck(O, wd)
            r.check(ok, 'fsck.k36fs clean (%s)' % (msg.splitlines()[-1] if msg else ''))
        elif action == 'reboot':
            g.send('reboot')
            if full: r.check(g.expect(r'acpi: reset through the FADT reset register', 60) is not None, 'reset via ACPICA')
            else:
                r.check(g.expect(r'proc: restarting', 60) is not None, 'reboot reaches the kernel')
                time.sleep(1)
                r.check('FADT reset register' not in g.text(), 'old reset path (no ACPICA reset)')
            r.check(g.wait_exit(30), 'machine reset (QEMU exited, -no-reboot)')
            ok, msg = fsck(O, wd)
            r.check(ok, 'fsck.k36fs clean (%s)' % (msg.splitlines()[-1] if msg else ''))
        elif action == 'powerdown-ignored':
            g.monitor('system_powerdown')
            time.sleep(3)
            r.check(g.qemu.poll() is None, 'system_powerdown ignored without ACPICA (expected)')
            g.send('poweroff')
            r.check(g.wait_exit(60), 'poweroff via the fallback path')
    finally:
        g.kill()
    return r


def storm_scenario(O, base, aml):
    r = Result('storm')
    wd = os.path.join(base, 'storm')
    prepare(O, wd, 'acpitest=storm net=off')
    g = Guest(wd, 'q35', '512M', ['-device', 'e1000,addr=0x3'], aml)
    try:
        m = g.expect(r'acpitest: storm (\S+) GSI (\d+): (\d+) interrupts, then (.*?) -> (PASS|FAIL)', 120, since_mark=False)
        r.check(m is not None and m.group(5) == 'PASS', 'storm test: %s' % (m.group(0) if m else 'no result'))
        r.check(re.search(r'acpi: interrupt storm on GSI \d+ .*MASKED', g.text()) is not None, 'storm logged and masked')
        r.check(g.login(), 'system usable after the storm (login)')
    finally:
        g.kill()
    return r


def ec_scenario(O, base, aml, name):
    """acpitest=ec / ecpower: the kernel's simulated EC behind the SSDT's EC0."""
    r = Result(name)
    wd = os.path.join(base, name)
    prepare(O, wd, 'acpitest=' + name)
    g = Guest(wd, 'q35', '512M', [], aml)
    try:
        boot_checks(g, r)
        t = g.text()
        r.check('the EC at ports 0x62/0x66 is SIMULATED' in t, 'simulated EC in use')
        r.check(re.search(r'acpi: EC \\_SB_\.EC0_: data 0x62, command 0x66, GPE 0x7', t) is not None,
                'EC found from the DSDT/SSDT (_CRS, _GPE), handler installed')
        r.check(re.search(r'acpi: thermal zone \\_TZ_\.TZ0_?: 45\.0 C', t) is not None,
                '_REG ran (ECOK) and AML read EC byte 0x30 through the handler (45.0 C)')
        r.check(re.search(r'acpi: AC adapter ADP1 off-line', t) is not None,
                'boot-time EC event: SCI_EVT -> QR_EC -> _Q20 -> Notify(ADP1)')
        if name == 'ecpower':
            r.check(g.expect(r'acpi: power button \(\\_SB_\.PWRB\): asking init', 60, since_mark=False) is not None,
                    'EC event _Q22 -> Notify(PWRB, 0x80) -> control-method power button -> init')
            r.check(g.expect(r'going down for power off', 30, since_mark=False) is not None, 'init shuts down')
            r.check(g.expect(r'acpi: entering S5', 60, since_mark=False) is not None, 'S5 through ACPICA')
            r.check(g.wait_exit(30), 'machine powered off (QEMU exited)')
            ok, msg = fsck(O, wd)
            r.check(ok, 'fsck.k36fs clean (%s)' % (msg.splitlines()[-1] if msg else ''))
            return r
        if not r.check(g.login(), 'login'): return r
        r.check(g.expect(r'acpi: battery BAT0 \(info change\)', 30, since_mark=False) is not None,
                'run-time EC event (injected from the timer interrupt): _Q21 -> Notify(BAT0, 0x81) on acpid')
        r.check(re.search(r'acpi: lid \\_SB_\.LID0 open \(notify\)', g.text()) is not None, '_Q21 -> Notify(LID0) -> _LID')
        out = g.run('acpi -V') or ''
        r.notes.append('acpi -V: ' + out.strip().replace('\r', '').replace('\n', ' | '))
        r.check('Thermal 0: ok, 45.0 degrees C' in out, 'acpi -t: _TMP from the EC')
        r.check('mode passive at temperature 85.0 degrees C' in out, 'EC write from _Q20 read back by _PSV (85.0)')
        out = g.run('acpi -s') or ''
        r.notes.append('acpi -s: ' + out.strip().replace('\r', '').replace('\n', ' | '))
        mq, mt = re.search(r'ec_queries (\d+)', out), re.search(r'ec_timeouts (\d+)', out)
        r.check('ec ok' in out and mq and int(mq.group(1)) >= 2 and mt and mt.group(1) == '0',
                'EC state ok, >= 2 queries, no timeouts')
        g.run('sync')
        g.send('poweroff')
        r.check(g.wait_exit(60), 'poweroff')
        ok, msg = fsck(O, wd)
        r.check(ok, 'fsck.k36fs clean (%s)' % (msg.splitlines()[-1] if msg else ''))
    finally:
        g.kill()
    return r


def hang_scenario(O, base, aml):
    r = Result('hang')
    wd = os.path.join(base, 'hang')
    prepare(O, wd, '')
    g = Guest(wd, 'q35', '512M', [], [aml, aml.replace('k36test', 'k36hang')])
    try:
        m = g.expect(r"acpi: WATCHDOG: '([^']*)' running for (\d+) s, AML method (\S+)", 60, since_mark=False)
        r.check(m is not None and 'HANG._INI' in m.group(3), 'watchdog names the stuck method (%s)' % (m.group(0) if m else 'none'))
        r.check(g.expect(r'AE_AML_LOOP_TIMEOUT', 60, since_mark=False) is not None, "ACPICA's loop limit ended the method")
        m = g.expect(r'acpi: ready in (\d+) ms', 60, since_mark=False)
        r.check(m is not None, 'bring-up completed (%s)' % (m.group(0) if m else 'no'))
        r.check(re.search(r'acpi: battery \\_SB_\.BAT0: present', g.text()) is not None, 'the rest of ACPI works')
        r.check(g.login(), 'login')
        g.send('poweroff')
        r.check(g.wait_exit(60), 'poweroff')
    finally:
        g.kill()
    return r


def main():
    args = [a for a in sys.argv[1:]]
    if not args or args[0].startswith('-'):
        print(__doc__)
        return 2
    O = os.path.abspath(args.pop(0))
    jobs, keep = 2, False
    names = []
    while args:
        a = args.pop(0)
        if a == '-j': jobs = int(args.pop(0))
        elif a == '--keep': keep = True
        else: names.append(a)
    base = os.path.join(O, 'acpi-tests')
    os.makedirs(base, exist_ok=True)
    aml = os.path.join(base, 'k36test.aml')
    for src in ('k36test', 'k36hang'):
        subprocess.run(['iasl', '-p', os.path.join(base, src), os.path.join(HERE, src + '.asl')], check=True,
                       stdout=subprocess.DEVNULL)
    all_s = {
        'q35': lambda: full_scenario(O, base, aml, 'q35'),
        'pc': lambda: full_scenario(O, base, aml, 'pc'),
        'mem256': lambda: simple_scenario(O, base, aml, 'mem256', mem='256M'),
        'mem4g': lambda: simple_scenario(O, base, aml, 'mem4g', mem='4G'),
        'reboot': lambda: simple_scenario(O, base, aml, 'reboot', action='reboot'),
        'storm': lambda: storm_scenario(O, base, aml),
        'hang': lambda: hang_scenario(O, base, aml),
        'debug': lambda: simple_scenario(O, base, aml, 'debug', cmdline='acpi=debug net=off',
                                         devices=nic_devices('q35')),
        'pcdebug': lambda: simple_scenario(O, base, aml, 'pcdebug', machine='pc', cmdline='acpi=debug', hotplug=True),
        'e1000': lambda: simple_scenario(O, base, aml, 'e1000', devices=E1000_DEVS, e1000='acpi'),
        'ec': lambda: ec_scenario(O, base, aml, 'ec'),
        'ecpower': lambda: ec_scenario(O, base, aml, 'ecpower'),
        's5fail': lambda: simple_scenario(O, base, aml, 's5fail', cmdline='acpitest=s5fail'),
        'off': lambda: simple_scenario(O, base, aml, 'off', cmdline='acpi=off', action='powerdown-ignored', full=False,
                                       devices=E1000_DEVS[:2], e1000='ich9'),
        'noaml': lambda: simple_scenario(O, base, aml, 'noaml', cmdline='acpi=noaml', full=False,
                                         devices=E1000_DEVS[:2], e1000='ich9'),
        'amlfail': lambda: simple_scenario(O, base, aml, 'amlfail', cmdline='acpitest=amlfail', full=False,
                                           devices=E1000_DEVS[:2], e1000='ich9'),
        'noamlreboot': lambda: simple_scenario(O, base, aml, 'noamlreboot', cmdline='acpi=noaml', full=False,
                                               action='reboot'),
    }
    names = names or list(all_s)
    with ThreadPoolExecutor(jobs) as ex:
        futs = [(n, ex.submit(all_s[n])) for n in names]
        results = []
        for n, f in futs:
            try:
                results.append(f.result())
            except Exception as e:
                rr = Result(n)
                rr.check(False, 'exception: %r' % e)
                results.append(rr)
    bad = 0
    for r in results:
        print('%-8s %s' % (r.name, 'PASS' if r.ok else 'FAIL'))
        for n in r.notes: print('    ' + n)
        for f in r.fails: print('    FAIL: ' + f)
        bad += not r.ok
    if not keep and not bad:
        for n in names: shutil.rmtree(os.path.join(base, n), ignore_errors=True)
    print('%d/%d scenarios passed (logs in %s)' % (len(results) - bad, len(results), base))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
