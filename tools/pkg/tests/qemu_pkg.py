#!/usr/bin/env python3
"""qemu_pkg.py - test pkg on kern36 in QEMU (host-side driver).

    python3 tools/pkg/tests/qemu_pkg.py O1 [--v2 O2] [--only guest,sudo,upgrade,powercut,gpt,http]
                                        [--powercuts N] [--http-port PORT]

O1 is a build directory with disk.img and k36fs.img (`make O=O1 all fsimage`), O2 (optional)
one with the packages of the next version, signed with O1's key:
    make packages O=O2 PKG_VERSION=5.0-2 PKG_KEY=O1/pkg-keys/kern36.sec
The tests work on copies of the images in O1/pkg-qemu/ and add a third disk (K36FS) with the
test repositories of e2e.sh, tools/pkg/tests/guest.sh and O2/repo.
  guest     guest.sh inside kern36 (install, verify, attacks, upgrade, simulated crashes)
  sudo      'pkg install' as a normal user is refused; 'sudo pkg update' works
  upgrade   the whole base system N -> N+1 from a file: source (kernel and bootloader on the
            FAT /boot included), reboot, check that the new kernel runs and everything verifies
  powercut  the same upgrade, with QEMU killed at N moments (a power cut), then reboot,
            'pkg recover', check that the system is entirely N or entirely N+1
  gpt       the same upgrade on a tools/mkdisk.sh disk (GPT: ESP partition + K36FS root)
  http      update + upgrade over HTTP from a server on the host (10.0.2.2), if the guest
            has networking
After every boot the images are checked on the host: fsck.k36fs (root) and fsck.fat -n (/boot).
Prints PASS/FAIL lines and a summary; exit status 1 on any failure."""
import os, re, shutil, socket, subprocess, sys, threading, time

HERE = os.path.dirname(os.path.abspath(__file__))
TOP = os.path.abspath(os.path.join(HERE, '..', '..', '..'))
P = F = 0

def ok(msg):
    global P
    P += 1
    print('PASS: ' + msg, flush=True)

def bad(msg):
    global F
    F += 1
    print('FAIL: ' + msg, flush=True)

def check(cond, msg):
    (ok if cond else bad)(msg)
    return cond

class Guest:
    """One QEMU run. Serial on a unix socket, read continuously by a thread."""
    def __init__(self, work, disks, net=False, tag='vm'):
        self.work = work
        self.ser = os.path.join(work, 'ser.sock')
        self.mon = os.path.join(work, 'mon.sock')
        for p in (self.ser, self.mon):
            if os.path.exists(p): os.unlink(p)
        vars_fd = os.path.join(work, 'OVMF_VARS.fd')
        if not os.path.exists(vars_fd):
            shutil.copy('/usr/share/OVMF/OVMF_VARS_4M.fd', vars_fd)
        cmd = ['qemu-system-x86_64', '-machine', 'q35', '-cpu', 'qemu64,+x2apic', '-m', '512M',
               '-drive', 'if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd',
               '-drive', 'if=pflash,format=raw,file=' + vars_fd, '-no-reboot',
               '-display', 'none', '-serial', 'unix:%s,server=on,wait=off' % self.ser,
               '-monitor', 'unix:%s,server=on,wait=off' % self.mon]
        for d in disks: cmd += ['-drive', 'format=raw,file=' + d]
        # net: False (no network), True (QEMU user networking) or the -netdev user,... string
        netdev = net if isinstance(net, str) else 'user,id=n0'
        cmd += ['-netdev', netdev, '-device', 'e1000,netdev=n0'] if net else ['-net', 'none']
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
        self.log = open(os.path.join(work, 'serial-%s.log' % tag), 'ab')
        threading.Thread(target=self._reader, daemon=True).start()

    def _reader(self):
        while True:
            try:
                d = self.sock.recv(4096)
            except OSError:
                return
            if not d: return
            with self.lock:
                self.buf += d
            self.log.write(d)
            self.log.flush()

    def text(self, start=0):
        with self.lock:
            return self.buf[start:].decode('utf-8', 'replace')

    def expect(self, regex, timeout=120):
        end = time.time() + timeout
        r = re.compile(regex)
        while time.time() < end:
            t = self.text(self.mark)
            m = r.search(t)
            if m:
                self.mark += len(t[:m.end()].encode('utf-8', 'replace'))
                return m
            if self.qemu.poll() is not None: return None
            time.sleep(0.05)
        return None

    def send(self, s):
        for ch in s.encode():
            self.sock.send(bytes([ch]))
            time.sleep(0.002)

    def login(self, user='root', pw='root', timeout=180):
        if not self.expect(r'login: ', timeout): return False
        self.send(user + '\n')
        if not self.expect(r'Password: ', 30): return False
        self.send(pw + '\n')
        return self.expect(r'[#$] $|[#$] \x1b', 30) is not None

    def run(self, cmd, timeout=300):
        """Run a shell command, return (exit status, output) or (None, output) on timeout."""
        start = len(self.buf)
        self.mark = start
        self.send(cmd + '; echo "__RC=$?__"\n')
        m = self.expect(r'__RC=(\d+)__', timeout)
        out = self.text(start)
        self.expect(r'[#$] $|[#$] \x1b', 10)
        return (int(m.group(1)) if m else None), out

    def kill(self):
        """A power cut: QEMU dies; nothing more reaches the disks."""
        self.qemu.kill()
        self.qemu.wait()
        self.sock.close()

    def poweroff(self, timeout=60, cmd='poweroff'):
        self.send(cmd + '\n')
        try:
            self.qemu.wait(timeout)
        except subprocess.TimeoutExpired:
            self.kill()
            return False
        self.sock.close()
        return True

def sh(cmd, **kw):
    return subprocess.run(cmd, shell=True, capture_output=True, text=True, **kw)

def fsck_images(O1, work, what):
    r = sh('%s/host/fsck.k36fs %s/k36fs.img' % (O1, work))
    check(r.returncode == 0, '%s: fsck.k36fs on the root image is clean' % what)
    if r.returncode: print(r.stdout[-800:], r.stderr[-400:])
    r = sh('fsck.fat -n %s/disk.img' % work)
    check(r.returncode == 0, '%s: fsck.fat -n on the EFI System Partition is clean' % what)
    if r.returncode: print(r.stdout[-800:])

def fresh_images(O1, work):
    for f in ('disk.img', 'k36fs.img'):
        shutil.copy(os.path.join(O1, f), os.path.join(work, f))

def mount_repo(g):
    """Find the unmounted K36FS disk (the repository disk) and mount it on /mnt/repo."""
    rc, out = g.run('lsblk')
    dev = None
    for line in out.splitlines():
        c = line.split()
        # NAME MAJ:MIN SIZE SECTOR RO TYPE CONTENT [MOUNTPOINT] MODEL
        if len(c) >= 7 and c[6] == 'k36fs' and (len(c) < 8 or not c[7].startswith('/')): dev = c[0]
    if not dev: return False
    rc, out = g.run('mkdir -p /mnt/repo && mount -r /dev/%s /mnt/repo' % dev)
    return rc == 0

def versions(g):
    rc, out = g.run('pkg list --installed')
    v = {}
    for line in out.splitlines():
        m = re.match(r'^([a-z0-9][a-z0-9+.-]*)\s+(\S+)\s+\[installed', line)
        if m: v[m.group(1)] = m.group(2)
    return v

def test_guest(O1, work, repodisk):
    fresh_images(O1, work)
    g = Guest(work, [work + '/disk.img', work + '/k36fs.img', repodisk], tag='guest')
    if not check(g.login(), 'guest: boot and log in'): g.kill(); return
    check(mount_repo(g), 'guest: repository disk mounted')
    rc, out = g.run('sh /mnt/repo/guest.sh /mnt/repo/t 2>&1', timeout=3000)
    for line in out.splitlines():
        line = line.strip()
        if line.startswith('PASS: '): ok('kern36: ' + line[6:])
        elif line.startswith('FAIL: '): bad('kern36: ' + line[6:])
        elif line.startswith('guest: '): print('  ' + line)
    check(rc is not None, 'guest: guest.sh finished')
    check(g.poweroff(), 'guest: clean poweroff')
    fsck_images(O1, work, 'after guest.sh')

def test_sudo(O1, work, repodisk):
    fresh_images(O1, work)
    g = Guest(work, [work + '/disk.img', work + '/k36fs.img', repodisk], tag='sudo')
    if not check(g.login('student', 'student'), 'sudo: log in as student'): g.kill(); return
    rc, out = g.run('pkg install editors')
    check(rc != 0 and 'are you root' in out, "sudo: 'pkg install' as student: 'are you root?'")
    rc, out = g.run('pkg verify | tail -1')
    check('0 problems' in out, 'sudo: read-only queries work for a normal user')
    g.send('sudo pkg remove -y editors; echo "__RC=$?__"\n')
    if g.expect(r'[Pp]assword', 30): g.send('student\n')
    m = g.expect(r'__RC=(\d+)__', 120)
    check(m is not None and m.group(1) == '0', "sudo: 'sudo pkg remove -y editors' works")
    rc, out = g.run('ls /bin/kilo')
    check(rc != 0, 'sudo: editors removed')
    check(g.poweroff(cmd='sudo poweroff'), 'sudo: clean poweroff')
    fsck_images(O1, work, 'after the sudo test')

def start_upgrade(O1, work, repodisk, tag):
    fresh_images(O1, work)
    g = Guest(work, [work + '/disk.img', work + '/k36fs.img', repodisk], tag=tag)
    if not g.login(): g.kill(); return None, None
    rc, before = g.run('uname -v')
    if not mount_repo(g): g.kill(); return None, None
    # lab images hold the kernel, the loader and the lab programs (/etc/pkg/hold): this test
    # upgrades the whole base system, so it lifts the hold
    g.run('rm -f /etc/pkg/hold; sync; mkdir -p /etc/pkg/sources.list.d; echo "# disabled by qemu_pkg.py" > /etc/pkg/sources.list; '
          'echo "repo file:///mnt/repo/base" > /etc/pkg/sources.list.d/base.list')
    rc, out = g.run('pkg update', timeout=300)
    if rc != 0: print(out[-1000:]); g.kill(); return None, None
    return g, before

def test_upgrade(O1, O2, work, repodisk):
    g, before = start_upgrade(O1, work, repodisk, 'upgrade')
    if not check(g is not None, 'upgrade: boot, mount the repository, pkg update'): return None
    v1 = versions(g)
    t0 = time.time()
    rc, out = g.run('pkg upgrade -y', timeout=1800)
    took = time.time() - t0
    check(rc == 0, 'upgrade: pkg upgrade -y of the base system (%d packages, %.0f s)' % (len(v1), took))
    if rc != 0: print(out[-2000:])
    check('kernel: reboot to start the new kernel' in out, 'upgrade: kernel postinst ran')
    v2 = versions(g)
    check(v1 and all(v2.get(n) == '5.0-2' for n in v1), 'upgrade: every package is now 5.0-2')
    rc, out = g.run('pkg verify')
    check(rc == 0, 'upgrade: pkg verify clean (including /boot on FAT)')
    if rc: print(out[-1500:])
    rc, out = g.run('ls /boot; sh -c "echo the shell still works"')
    check('kernel.old' in out and 'still works' in out, 'upgrade: /boot/kernel.old kept; the new /bin/sh runs')
    g.send('reboot\n')
    try: g.qemu.wait(120)
    except subprocess.TimeoutExpired: g.kill()
    fsck_images(O1, work, 'after the upgrade')
    # the new kernel on the ESP is the N+1 kernel, the old one is kept as kernel.old
    sh('rm -f %s/k.new %s/k.old' % (work, work))
    sh('mcopy -i %s/disk.img ::/kernel.elf %s/k.new && mcopy -i %s/disk.img ::/kernel.old %s/k.old' % (work, work, work, work))
    check(sh('cmp %s/k.new %s/kernel.elf' % (work, O2)).returncode == 0, 'upgrade: /boot/kernel.elf is the new kernel (host check with mtools)')
    check(sh('cmp %s/k.old %s/kernel.elf' % (work, O1)).returncode == 0, 'upgrade: /boot/kernel.old is the previous kernel')
    # reboot into the new kernel (a new QEMU on the same disks)
    g = Guest(work, [work + '/disk.img', work + '/k36fs.img', repodisk], tag='upgrade-boot2')
    if not check(g.login(), 'upgrade: the upgraded system boots and accepts a login'): g.kill(); return took
    rc, after = g.run('uname -v')
    b = re.search(r'#1 .*', before or ''); a = re.search(r'#1 .*', after or '')
    check(a and b and a.group(0).strip() != b.group(0).strip(),
          'upgrade: running the new kernel (%s -> %s)' % (b.group(0).strip() if b else '?', a.group(0).strip() if a else '?'))
    rc, out = g.run('pkg verify')
    check(rc == 0, 'upgrade: pkg verify clean after the reboot')
    v = versions(g)
    check(v and all(x == '5.0-2' for x in v.values()), 'upgrade: pkg list --installed: all 5.0-2')
    check(g.poweroff(), 'upgrade: clean poweroff')
    fsck_images(O1, work, 'after the reboot')
    return took

def test_powercut(O1, work, repodisk, took, n):
    if not took: took = 60
    for i in range(n):
        delay = took * (i + 0.5) / n
        g, before = start_upgrade(O1, work, repodisk, 'cut%d' % i)
        if g is None: bad('power cut %d: setup failed' % i); continue
        g.send('pkg upgrade -y\n')
        time.sleep(delay)
        out = g.text(g.mark)
        g.kill()
        stage = 'before unpacking'
        if 'Installing...' in out: stage = 'while installing (after the commit point)'
        elif 'Unpacking...' in out: stage = 'while unpacking'
        if 'Running postinst' in out: stage = 'after installing (postinst)'
        if '__RC' in out or 'packages will' not in out and delay > took: stage = 'after the end'
        # fsck.k36fs before the next mount: the journal may hold committed transactions
        # (reported as free-count differences until a mount checkpoints them, docs/vfs.md)
        g = Guest(work, [work + '/disk.img', work + '/k36fs.img', repodisk], tag='cut%d-boot2' % i)
        label = 'power cut %d at %.0f s (%s)' % (i, delay, stage)
        if not check(g.login(), label + ': the system boots again'): g.kill(); continue
        rc, out = g.run('pkg recover')
        check(rc == 0, label + ': pkg recover')
        v = versions(g)
        vs = set(v.values())
        check(len(vs) == 1, label + ': all packages at one version: %s' % sorted(vs))
        rc, out = g.run('pkg verify')
        check(rc == 0, label + ': pkg verify clean')
        if rc: print(out[-1500:])
        rc, unam = g.run('uname -v')
        if vs == {'5.0-1'}:
            # the interrupted upgrade can be completed now
            rc, out = g.run('rm -f /etc/pkg/hold; mkdir -p /mnt/repo; mount -r /dev/ahci2 /mnt/repo; pkg upgrade -y', timeout=1800)
            check(rc == 0, label + ': the upgrade can be run again and completes')
        check(g.poweroff(), label + ': clean poweroff')
        fsck_images(O1, work, label)

def test_gpt(O1, O2, work, repodisk):
    """The installed-system layout (tools/mkdisk.sh): one GPT disk with the EFI System
    Partition and the K36FS root partition, as on the laptop."""
    img = os.path.join(work, 'gpt.img')
    r = sh('cd %s && sh tools/mkdisk.sh -o %s -s 192 %s' % (TOP, img, O1))
    if not check(r.returncode == 0, 'gpt: tools/mkdisk.sh image (GPT: ESP + K36FS root)'): print(r.stdout, r.stderr); return
    g = Guest(work, [img, repodisk], tag='gpt')
    if not check(g.login(), 'gpt: boot and log in'): g.kill(); return
    rc, out = g.run('mount')
    check(re.search(r'ahci0p1 on /boot type vfat', out) is not None, 'gpt: mountboot mounted the EFI System Partition (ahci0p1) on /boot')
    rc, out = g.run('pkg verify')
    check(rc == 0, 'gpt: pkg verify clean on the fresh system')
    rc, before = g.run('uname -v')
    if not check(mount_repo(g), 'gpt: repository disk mounted'): g.kill(); return
    g.run('rm -f /etc/pkg/hold; mkdir -p /etc/pkg/sources.list.d; echo "# disabled" > /etc/pkg/sources.list; echo "repo file:///mnt/repo/base" > /etc/pkg/sources.list.d/base.list')
    rc, out = g.run('pkg update && pkg upgrade -y', timeout=1800)
    check(rc == 0, 'gpt: upgrade to 5.0-2')
    g.send('reboot\n')
    try: g.qemu.wait(120)
    except subprocess.TimeoutExpired: g.kill()
    g = Guest(work, [img, repodisk], tag='gpt-boot2')
    if not check(g.login(), 'gpt: the upgraded system boots'): g.kill(); return
    rc, after = g.run('uname -v')
    check(before.split('#1')[-1].strip() != after.split('#1')[-1].strip(), 'gpt: running the new kernel')
    rc, out = g.run('pkg verify')
    check(rc == 0, 'gpt: pkg verify clean after the reboot')
    check(g.poweroff(), 'gpt: clean poweroff')
    # check both partitions on the host
    p1 = sh("sgdisk -i 1 %s | awk '/First sector/ {print $3}'" % img).stdout.strip()
    p1e = sh("sgdisk -i 1 %s | awk '/Last sector/ {print $3}'" % img).stdout.strip()
    sh('dd if=%s of=%s/esp.img bs=512 skip=%s count=%d 2>/dev/null' % (img, work, p1, int(p1e) - int(p1) + 1))
    r = sh('fsck.fat -n %s/esp.img' % work)
    check(r.returncode == 0, 'gpt: fsck.fat -n on the ESP partition is clean')
    p2 = int(sh("sgdisk -i 2 %s | awk '/First sector/ {print $3}'" % img).stdout.strip())
    p2e = int(sh("sgdisk -i 2 %s | awk '/Last sector/ {print $3}'" % img).stdout.strip())
    r = sh('%s/host/fsck.k36fs %s@%d:%d' % (O1, img, p2 * 512, (p2e - p2 + 1) // 8 * 4096))
    check(r.returncode == 0, 'gpt: fsck.k36fs on the root partition is clean')
    if r.returncode: print(r.stdout[-600:])
    os.unlink(img)

def test_http(O1, work, base, port):
    srv = subprocess.Popen([sys.executable, '-I', '-m', 'http.server', str(port), '--bind', '127.0.0.1', '--directory', base],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        fresh_images(O1, work)
        g = Guest(work, [work + '/disk.img', work + '/k36fs.img'], net=True, tag='http')
        if not check(g.login(), 'http: boot with networking'): g.kill(); return
        time.sleep(5)
        g.run('rm -f /etc/pkg/hold; echo "repo http://10.0.2.2:%d" > /etc/pkg/sources.list' % port)
        rc, out = g.run('pkg update', timeout=600)
        if not check(rc == 0, 'http: pkg update from http://10.0.2.2:%d (kern36 sockets + HTTP client)' % port):
            print(out[-1500:])
            g.kill()
            return
        rc, out = g.run('pkg upgrade -y', timeout=3600)
        check(rc == 0, 'http: pkg upgrade -y over HTTP')
        if rc: print(out[-1500:])
        rc, out = g.run('pkg verify')
        check(rc == 0, 'http: pkg verify clean')
        check(g.poweroff(), 'http: clean poweroff')
        fsck_images(O1, work, 'after the http test')
    finally:
        srv.kill()

def main():
    args = sys.argv[1:]
    if not args: print(__doc__); return 2
    O1 = os.path.abspath(args.pop(0))
    O2 = None; only = None; ncuts = 6; port = 8080
    while args:
        a = args.pop(0)
        if a == '--v2': O2 = os.path.abspath(args.pop(0))
        elif a == '--only': only = args.pop(0).split(',')
        elif a == '--powercuts': ncuts = int(args.pop(0))
        elif a == '--http-port': port = int(args.pop(0))
        else: print(__doc__); return 2
    want = lambda t: only is None or t in only
    work = os.path.join(O1, 'pkg-qemu')
    os.makedirs(work, exist_ok=True)
    rd = os.path.join(work, 'repodisk')
    shutil.rmtree(rd, ignore_errors=True)
    os.makedirs(rd)
    r = sh('sh %s/e2e.sh %s --repos %s/t' % (HERE, O1, rd))
    if r.returncode: print(r.stdout, r.stderr); return 1
    shutil.copy(os.path.join(HERE, 'guest.sh'), rd)
    if O2: shutil.copytree(os.path.join(O2, 'repo'), os.path.join(rd, 'base'))
    repodisk = os.path.join(work, 'repo.img')
    if os.path.exists(repodisk): os.unlink(repodisk)
    sh('truncate -s 192M %s' % repodisk)
    r = sh('%s/host/mkfs.k36fs -L pkgrepo -d %s %s' % (O1, rd, repodisk))
    if r.returncode: print(r.stdout, r.stderr); return 1
    if want('guest'): test_guest(O1, work, repodisk)
    if want('sudo'): test_sudo(O1, work, repodisk)
    took = None
    if O2 and want('upgrade'): took = test_upgrade(O1, O2, work, repodisk)
    if O2 and want('powercut') and ncuts: test_powercut(O1, work, repodisk, took, ncuts)
    if O2 and want('gpt'): test_gpt(O1, O2, work, repodisk)
    if O2 and want('http'): test_http(O1, work, os.path.join(O2, 'repo'), port)
    print('qemu_pkg: %d passed, %d failed' % (P, F))
    return 1 if F else 0

if __name__ == '__main__':
    sys.exit(main())
