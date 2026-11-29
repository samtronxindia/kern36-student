#!/usr/bin/env python3
"""run_usb_tests.py - USB stack tests in QEMU (xHCI, HID keyboards, hubs, mass storage).

    python3 kernel/tests/usb/run_usb_tests.py O_DIR [TEST ...] [--loops N]
    (or kernel/tests/usb/run.sh [TEST ...], which builds the images first)

O_DIR is a build directory with disk.img and k36fs.img (`make image fsimage O=...`).
Every test boots its own QEMU; logs go to O_DIR/usbtest/<test>.log. Scratch images are made
in O_DIR/usbtest/ with mtools/sgdisk/mkfs.vfat and the K36FS host tools in O_DIR/host/.
Exit status 0 when every selected test passed.
"""
import hashlib, os, re, shutil, subprocess, sys, time, traceback
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from usbqemu import Guest

K36FS_GUID = '4B333646-5331-4B45-8000-4B45524E3336'
O = None
W = None
LOOPS = 30


def sh(*cmd, **kw):
    return subprocess.run(list(cmd), check=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, **kw).stdout.decode()


def md5(data):
    return hashlib.md5(data).hexdigest()


# ---------------------------------------------------------------- images
def disk_with_cmdline(cmdline):
    """A copy of the boot disk with \\kern36.cfg holding the kernel command line."""
    name = 'boot-%s.img' % re.sub(r'[^a-z0-9]+', '_', cmdline)
    path = os.path.join(W, name)
    shutil.copy(os.path.join(O, 'disk.img'), path)
    cfg = os.path.join(W, 'kern36.cfg')
    with open(cfg, 'w') as f:
        f.write(cmdline + '\n')
    sh('mcopy', '-o', '-i', path, cfg, '::/kern36.cfg')
    return path


def k36fs_stick(name, mb=32, populate=None, label='usbstick'):
    """Whole-disk K36FS image (no partition table)."""
    path = os.path.join(W, name)
    src = os.path.join(W, name + '.d')
    shutil.rmtree(src, ignore_errors=True)
    os.makedirs(src)
    for fn, data in (populate or {}).items():
        with open(os.path.join(src, fn), 'wb') as f:
            f.write(data)
    if os.path.exists(path):
        os.unlink(path)
    sh('truncate', '-s', '%dM' % mb, path)
    sh(os.path.join(O, 'host', 'mkfs.k36fs'), '-q', '-L', label, '-d', src, path)
    return path


def gpt_root_stick(name):
    """GPT disk whose partition 1 has the K36FS type and holds a copy of the root fs."""
    path = os.path.join(W, name)
    root = os.path.join(O, 'k36fs.img')
    size = os.path.getsize(root)
    if os.path.exists(path):
        os.unlink(path)
    sh('truncate', '-s', str(size + 4 * 1024 * 1024), path)
    sh('sgdisk', '-n', '1:2048:+%dK' % (size // 1024), '-t', '1:' + K36FS_GUID, '-c', '1:kern36-root', path)
    with open(root, 'rb') as fi, open(path, 'r+b') as fo:
        fo.seek(2048 * 512)
        shutil.copyfileobj(fi, fo)
    return path


def fat_stick(name, files, mb=64):
    path = os.path.join(W, name)
    if os.path.exists(path):
        os.unlink(path)
    sh('mkfs.vfat', '-F', '32', '-C', '-n', 'USBFAT', path, str(mb * 1024))
    for fn, data in files.items():
        tmp = os.path.join(W, 'fatsrc-' + fn)
        with open(tmp, 'wb') as f:
            f.write(data)
        sh('mcopy', '-i', path, tmp, '::/' + fn)
    return path


def k36cat(img, path):
    return subprocess.run([os.path.join(O, 'host', 'k36fs-debug'), img, 'cat', path],
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE).stdout


def k36fsck(img):
    r = subprocess.run([os.path.join(O, 'host', 'fsck.k36fs'), img], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    return r.returncode == 0, r.stdout.decode()


# ---------------------------------------------------------------- helpers
class Fail(Exception):
    pass


def check(cond, msg):
    if not cond:
        raise Fail(msg)


def boot(name, **kw):
    kw.setdefault('log_name', os.path.join('usbtest', name + '.log'))
    kw.setdefault('tag', 'ut')
    return Guest(O, **kw)


def login_serial(g, timeout=90):
    g.expect(r'login:', timeout)
    time.sleep(0.3)
    g.serial_send('root\n')
    g.expect(r'[Pp]assword:', 30)
    g.serial_send('root\n')
    g.expect(r'# $', 30)


def run(g, cmd, timeout=60):
    """Run a shell command over the serial console, return its output (prompt excluded)."""
    start = len(g.text())
    g.mark = start                    # only a prompt printed after this command counts
    g.serial_send(cmd + '\n')
    g.expect(r'\n[^\n]*# $', timeout)
    out = g.text()[start:]
    out = out.split('\n', 1)[1] if '\n' in out else ''
    return out.rsplit('\n', 1)[0].replace('\r', '')


def stats(g):
    out = run(g, 'lsusb -s')
    m = re.search(r'dma_pages (\d+) devices (\d+) usbd (\d+) slots (\d+)', out)
    check(m, 'no stats from lsusb -s: %r' % out)
    return int(m.group(1)), int(m.group(2)), int(m.group(4))


def mem_used_kib(g):
    out = run(g, 'free -k')
    m = re.search(r'Mem:\s+\d+\s+(\d+)', out)
    check(m, 'no free output: %r' % out)
    return int(m.group(1))


def wait_log(g, pattern, timeout=20):
    end = time.time() + timeout
    while time.time() < end:
        if re.search(pattern, g.text()):
            return True
        time.sleep(0.1)
    raise Fail('log never showed %r' % pattern)


def count_log(g, pattern):
    return len(re.findall(pattern, g.text()))


def type_line(g, text):
    g.type(text + '\n')


# ---------------------------------------------------------------- tests
def t_utm_keyboard(xhci='nec-usb-xhci', name='utm_keyboard', ps2=False):
    """UTM's default VM: NEC xHCI (PCI 1033:0194), no PS/2 controller, USB keyboard + tablet.
    Log in and use the shell with the USB keyboard only; every key class.
    ps2=True: the same key session on the PS/2 keyboard (no USB keyboard), which shows that
    both produce the same characters and escape sequences."""
    g = boot(name, xhci=xhci, no_ps2=not ps2,
             devices=['usb-tablet,bus=xhci.0'] + ([] if ps2 else ['usb-kbd,bus=xhci.0,id=kbd0']))
    try:
        g.expect(r'login:', 90)
        if ps2:
            check(g.seen(r'ps2kbd: i8042 ready') and not g.seen(r'keyboard \(boot'), 'not a PS/2-only setup')
        else:
            check(g.seen(r'ps2kbd: no i8042 controller'), 'PS/2 controller unexpectedly present')
            check(g.seen(r'usb 1-\d+: keyboard \(boot protocol\)'), 'keyboard not bound')
        check(g.seen(r'interface 0 \(class 03\.00\.00, HID\): no driver, left alone'), 'tablet not left alone')
        time.sleep(0.5)
        g.type('root\n')
        g.expect(r'[Pp]assword:', 20)
        g.type('root\n')
        g.expect(r'# $', 20)
        # letters, digits, shifted symbols
        type_line(g, "echo 'The Quick-Brown_Fox 0123456789 !@#$%^&*() =+[]{};:\",.<>/?\\| `~'")
        g.expect(r"\nThe Quick-Brown_Fox 0123456789 !@#\$%\^&\*\(\) =\+\[\]\{\};:\",\.<>/\?\\\| `~\r?\n", 10)
        type_line(g, 'echo "it\'s"')
        g.expect(r"\nit's\r?\n", 10)
        # caps lock: letters only, inverted by shift
        g.type('echo ')
        g.key('caps_lock'); g.type('abc'); g.key('shift-d'); g.type('1'); g.key('caps_lock'); g.type('e\n')
        g.expect(r'ABCd1e', 10)
        # backspace, arrows, home/end, delete
        g.type('echo abx'); g.key('backspace'); g.type('c\n')
        g.expect(r'\nabc\r?\n', 10)
        g.type('echo abd'); g.key('left'); g.type('c\n')
        g.expect(r'\nabcd\r?\n', 10)
        g.type('cho mid'); g.key('home'); g.type('e'); g.key('end'); g.type('dle\n')
        g.expect(r'\nmiddle\r?\n', 10)
        g.type('echo XYZ'); g.key('home'); g.key('right'); g.key('delete'); g.type('c\n')   # Delete removes 'c'
        g.expect(r'\nXYZ\r?\n', 10)
        g.key('up'); g.key('ret')              # history: same command again
        g.expect(r'\nXYZ\r?\n', 10)
        # function keys produce nothing
        g.type('echo f'); g.key('f1'); g.key('f5'); g.key('f12'); g.key('print'); g.type('g\n')
        g.expect(r'\nfg\r?\n', 10)
        # keypad: Num Lock on -> digits; off -> navigation
        g.type('echo '); g.key('num_lock'); g.key('kp_1'); g.key('kp_2'); g.key('kp_add'); g.key('kp_multiply')
        g.key('kp_subtract'); g.key('kp_divide'); g.key('kp_decimal'); g.key('num_lock'); g.key('kp_enter')
        g.expect(r'\n12\+\*-/\.\r?\n', 10)
        g.type('echo ab'); g.key('kp_4'); g.type('X\n')     # Num Lock off: kp_4 = left
        g.expect(r'\naXb\r?\n', 10)
        # ctrl: Ctrl+C interrupts, Ctrl+U kills the line, Ctrl+D at an empty cat ends input
        type_line(g, 'sleep 30')
        time.sleep(1.0)
        t0 = time.time()
        g.key('ctrl-c')
        g.expect(r'# $', 10)
        check(time.time() - t0 < 5, 'Ctrl+C did not interrupt sleep')
        g.type('garbage'); g.key('ctrl-u'); type_line(g, 'echo killed-ok')
        g.expect(r'\nkilled-ok\r?\n', 10)
        type_line(g, 'cat')
        time.sleep(0.5)
        g.type('line1\n')
        g.expect(r'line1\r?\nline1', 10)
        g.key('ctrl-d')
        g.expect(r'# $', 10)
        if ps2:          # QEMU's PS/2 keyboard has no typematic repeat to compare with
            return 'PS/2 keyboard: the same key session gives the same characters and sequences'
        # typematic: hold a key 1.5 s -> repeats (500 ms delay, ~30/s)
        g.type('echo ')
        g.key('x', 1500)
        g.type('\n')
        m = g.expect(r'\n(x+)\r?\n', 10)
        n = len(m.group(1))
        check(15 <= n <= 60, 'typematic produced %d characters' % n)
        out = run(g, 'lsusb')
        check('hid-kbd' in out and 'Tablet' in out, 'lsusb: %r' % out)
        return '%s, no PS/2: login, all key classes OK, typematic %d chars' % (xhci, n)
    finally:
        g.quit()


def t_utm_keyboard_qemu():
    """The same with QEMU's own xHCI model (qemu-xhci, PCI 1b36:000d)."""
    return t_utm_keyboard('qemu-xhci', 'utm_keyboard_qemu')


def t_ps2_same_keys():
    """The key session of utm_keyboard typed on the PS/2 keyboard: same results."""
    return t_utm_keyboard('qemu-xhci', 'ps2_same_keys', ps2=True)


KEY_SEQ = ['a', 'shift-a', '1', 'shift-1', 'tab', 'shift-tab', 'esc', 'pgup', 'pgdn', 'insert', 'delete',
           'home', 'end', 'up', 'down', 'right', 'left', 'ctrl-a', 'ctrl-e', 'ctrl-t', 'ctrl-bracket_right',
           'ctrl-1', 'alt-b', 'f1', 'f12', 'num_lock', 'kp_7', 'kp_0', 'kp_decimal', 'num_lock', 'kp_8', 'kp_5',
           'kp_decimal', 'kp_multiply', 'kp_divide', 'kp_subtract', 'kp_add', 'caps_lock', 'b', 'shift-b',
           'semicolon', 'caps_lock', 'ret']
KEY_BYTES = ('61 41 31 21 09 09 1b 1b 5b 35 7e 1b 5b 36 7e 1b 5b 32 7e 1b 5b 33 7e 1b 5b 48 1b 5b 46 '
             '1b 5b 41 1b 5b 42 1b 5b 43 1b 5b 44 01 05 14 1d 62 37 30 2e 1b 5b 41 1b 5b 33 7e 2a 2f '
             '2d 2b 42 62 3b 0a')


def key_dump(ps2):
    """Type KEY_SEQ into `hexdump -C` (the terminal in cooked mode) and return the bytes."""
    g = boot('key_bytes_' + ('ps2' if ps2 else 'usb'), xhci='qemu-xhci', no_ps2=not ps2,
             devices=[] if ps2 else ['usb-kbd,bus=xhci.0'])
    try:
        login_serial(g)
        check(g.seen(r'keyboard \(boot') != ps2, 'wrong keyboard setup')
        g.mark = len(g.text())
        g.serial_send('hexdump -C; echo HD-DONE\n')
        time.sleep(1.0)
        for k in KEY_SEQ:
            g.key(k)
            time.sleep(0.03)
        time.sleep(0.3)
        g.key('ctrl-d')
        g.expect(r'HD-DONE', 15)
        dump = g.text()[g.mark:]
        hexes = []
        for line in dump.splitlines():
            m = re.match(r'^[0-9a-f]{8}  ((?:[0-9a-f]{2} {1,2})+)', line)
            if m:
                hexes += m.group(1).split()
        return ' '.join(hexes)
    finally:
        g.quit()


def t_key_bytes():
    """Every key class, byte for byte: the same key presses on a USB keyboard (no PS/2
    controller) and on the PS/2 keyboard (no USB keyboard) must give identical bytes, and
    the expected ones (ANSI sequences, control characters, keypad with/without Num Lock,
    Caps Lock on letters only, Alt and F-keys ignored)."""
    usb = key_dump(False)
    ps2 = key_dump(True)
    check(usb == ps2, 'USB and PS/2 differ:\n usb %s\n ps2 %s' % (usb, ps2))
    check(usb == KEY_BYTES, 'unexpected bytes:\n got  %s\n want %s' % (usb, KEY_BYTES))
    return '%d key presses -> %d bytes, identical on USB and PS/2' % (len(KEY_SEQ), len(usb.split()))


def t_ps2_and_usb():
    """PS/2 and USB keyboards together, USB keyboard unplugged and re-plugged, two USB
    keyboards at once."""
    g = boot('ps2_and_usb', devices=['usb-kbd,bus=xhci.0,id=k1'])
    try:
        login_serial(g)
        check(g.seen(r'ps2kbd: i8042 ready'), 'no PS/2')
        type_line(g, 'echo via-usb-one')
        g.expect(r'\nvia-usb-one\r?\n', 10)
        g.hmp('device_del k1')
        wait_log(g, r'usb 1-\d+: disconnected')
        time.sleep(0.5)
        type_line(g, 'echo via-ps2')                  # no USB keyboard: QEMU sends to PS/2
        g.expect(r'\nvia-ps2\r?\n', 10)
        g.hmp('device_add usb-kbd,bus=xhci.0,id=k2')
        g.hmp('device_add usb-kbd,bus=xhci.0,id=k3')
        end = time.time() + 15
        while count_log(g, r'keyboard \(boot protocol\)') < 3 and time.time() < end:
            time.sleep(0.2)
        check(count_log(g, r'keyboard \(boot protocol\)') == 3, 'hot-plugged keyboards not bound')
        time.sleep(0.5)
        type_line(g, 'echo via-usb-again')
        g.expect(r'\nvia-usb-again\r?\n', 10)
        out = run(g, 'lsusb')
        check(out.count('hid-kbd') == 2, 'expected 2 keyboards: %r' % out)
        return 'PS/2 + USB, hotplug, 2 USB keyboards OK'
    finally:
        g.quit()


def storage_roundtrip(g, dev, fstype, expect_file, expect_data, write_name, write_data):
    """Mount dev on /mnt, check a file, write a file (via the guest shell), unmount."""
    opts = '-t vfat ' if fstype == 'vfat' else ''
    out = run(g, 'mkdir -p /mnt; mount %s/dev/%s /mnt && echo MOUNTED' % (opts, dev))
    check('MOUNTED' in out, 'mount failed: %r' % out)
    got = run(g, 'cat /mnt/%s' % expect_file) if len(expect_data) < 200 else None
    if got is not None:
        check(got.strip() == expect_data.decode().strip(), 'read back %r' % got)
    # write: a small text file and a copy of a big binary
    run(g, "echo '%s' > /mnt/%s" % (write_data, write_name))
    run(g, 'cp /bin/sh /mnt/sh.copy')
    out = run(g, 'cmp /bin/sh /mnt/sh.copy && echo SAME')
    check('SAME' in out, 'cmp after copy: %r' % out)
    out = run(g, 'sync; umount /mnt && echo UNMOUNTED')
    check('UNMOUNTED' in out, 'umount failed: %r' % out)


def t_storage_k36fs_usb3():
    data = os.urandom(300000)
    img = k36fs_stick('k36-ss.img', populate={'hello.txt': b'hello from the host\n', 'big.bin': data})
    g = boot('storage_k36fs_usb3', drives=[(img, '')],
             devices=['usb-storage,bus=xhci.0,drive=ud0,serial=SS1', 'usb-kbd,bus=xhci.0'])
    try:
        login_serial(g)
        check(g.seen(r'super-speed device 46f4:0001'), 'stick not on a USB3 port')
        check(g.seen(r'usb0: "QEMU QEMU HARDDISK", 32 MiB'), 'usb0 not registered')
        storage_roundtrip(g, 'usb0', 'k36fs', 'hello.txt', b'hello from the host', 'guest.txt', 'written by kern36')
        out = run(g, 'mount -r /dev/usb0 /mnt && cp /mnt/big.bin /tmp/b && cmp /tmp/b /mnt/big.bin && echo BIGSAME; umount /mnt')
        check('BIGSAME' in out, out)
    finally:
        g.quit()
    ok, msg = k36fsck(img)
    check(ok, 'fsck after guest writes: ' + msg)
    check(k36cat(img, '/guest.txt').strip() == b'written by kern36', 'guest.txt on the host: %r' % k36cat(img, '/guest.txt'))
    sh_host = open(os.path.join(O, 'user-root', 'bin', 'sh'), 'rb').read()
    check(k36cat(img, '/sh.copy') == sh_host, 'sh.copy differs on the host')
    check(k36cat(img, '/big.bin') == data, 'big.bin changed')
    return 'K36FS on super-speed stick: read, write (%d KiB copy) verified on the host, fsck clean' % (len(sh_host) // 1024)


def t_storage_fat_usb2():
    payload = b'FAT file content 123\n'
    img = fat_stick('fat-hs.img', {'README.TXT': payload})
    g = boot('storage_fat_usb2', xhci_opts='p2=8,p3=4', drives=[(img, '')],
             devices=['usb-storage,bus=xhci.0,port=6,drive=ud0,serial=HS1'])
    try:
        login_serial(g)
        check(g.seen(r'usb 1-\d+: high-speed device 46f4:0001'), 'stick not high-speed on a USB2 port')
        storage_roundtrip(g, 'usb0', 'vfat', 'README.TXT', payload, 'GUEST.TXT', 'fat write from kern36')
    finally:
        g.quit()
    got = sh('mtype', '-i', img, '::/GUEST.TXT')
    check('fat write from kern36' in got, 'GUEST.TXT on the host: %r' % got)
    tmp = os.path.join(W, 'sh.copy.fat')
    sh('mcopy', '-o', '-i', img, '::/SH.COPY', tmp)
    sh_host = open(os.path.join(O, 'user-root', 'bin', 'sh'), 'rb').read()
    check(open(tmp, 'rb').read() == sh_host, 'SH.COPY differs')
    fsck = subprocess.run(['fsck.vfat', '-n', img], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    check(fsck.returncode == 0, 'fsck.vfat: ' + fsck.stdout.decode())
    return 'FAT32 on high-speed stick (USB2 port): read, write verified with mtools, fsck.vfat clean'


def t_storage_4k():
    data = os.urandom(200000)
    img = k36fs_stick('k36-4k.img', populate={'f.bin': data})
    # usb-storage does not pass logical_block_size to its internal SCSI disk in QEMU 8.2: use a
    # Bulk-Only "usb-bot" adapter with an explicit scsi-hd.
    g = boot('storage_4k', drives=[(img, '')],
             devices=['usb-bot,bus=xhci.0,id=bot0',
                      'scsi-hd,bus=bot0.0,drive=ud0,logical_block_size=4096,physical_block_size=4096'])
    try:
        login_serial(g)
        check(g.seen(r'usb0: .*\(\d+ x 4096 bytes\)'), 'not 4096-byte blocks')
        out = run(g, 'mount /dev/usb0 /mnt && cp /mnt/f.bin /mnt/g.bin && cmp /mnt/f.bin /mnt/g.bin && echo SAME; sync; umount /mnt')
        check('SAME' in out, out)
    finally:
        g.quit()
    ok, msg = k36fsck(img)
    check(ok, msg)
    check(k36cat(img, '/g.bin') == data, 'g.bin on the host differs')
    return '4096-byte logical blocks: K36FS read/write, host check OK'


def stick_names(g):
    """{path: (speed, 'usbN')} from the boot log."""
    t = g.text()
    speed = dict(re.findall(r'usb (\d-[\d.]+): (\w+)-speed device 46f4:0001', t))
    names = dict(re.findall(r'usb (\d-[\d.]+): (usb\d+): "QEMU', t))
    return {p: (speed.get(p), n) for p, n in names.items()}


def t_storage_cross():
    """The other two combinations, at the same time: a K36FS stick on a USB2 port (high
    speed) and a FAT32 stick on a USB3 port (super speed): two block devices, both read and
    written, the data compared on the host."""
    kdata = os.urandom(150000)
    kimg = k36fs_stick('k36-hs.img', populate={'k.bin': kdata, 'k.txt': b'k36fs on usb2\n'})
    fimg = fat_stick('fat-ss.img', {'F.TXT': b'fat on usb3\n'})
    g = boot('storage_cross', xhci_opts='p2=8,p3=4', drives=[(kimg, ''), (fimg, '')],
             devices=['usb-storage,bus=xhci.0,port=6,drive=ud0,serial=HS2',
                      'usb-storage,bus=xhci.0,drive=ud1,serial=SS2'])
    try:
        login_serial(g)
        st = stick_names(g)
        hs = [n for sp, n in st.values() if sp == 'high']
        ss = [n for sp, n in st.values() if sp == 'super']
        check(len(hs) == 1 and len(ss) == 1, 'sticks: %r' % st)
        # which one is which: the K36FS stick is the high-speed one (port 6 is a USB2 port)
        storage_roundtrip(g, hs[0], 'k36fs', 'k.txt', b'k36fs on usb2', 'guest2.txt', 'k36 via usb2')
        storage_roundtrip(g, ss[0], 'vfat', 'F.TXT', b'fat on usb3', 'GUEST3.TXT', 'fat via usb3')
        out = run(g, 'mount -r /dev/%s /mnt && cmp /mnt/k.bin /mnt/k.bin && cat /mnt/k.bin | wc -c; umount /mnt' % hs[0])
        check('150000' in out, out)
    finally:
        g.quit()
    ok, msg = k36fsck(kimg)
    check(ok, 'fsck: ' + msg)
    check(k36cat(kimg, '/guest2.txt').strip() == b'k36 via usb2', 'guest2.txt on the host')
    sh_host = open(os.path.join(O, 'user-root', 'bin', 'sh'), 'rb').read()
    check(k36cat(kimg, '/sh.copy') == sh_host, 'sh.copy (K36FS, USB2) differs on the host')
    check(k36cat(kimg, '/k.bin') == kdata, 'k.bin changed')
    got = sh('mtype', '-i', fimg, '::/GUEST3.TXT')
    check('fat via usb3' in got, 'GUEST3.TXT on the host: %r' % got)
    tmp = os.path.join(W, 'sh.copy.fat3')
    sh('mcopy', '-o', '-i', fimg, '::/SH.COPY', tmp)
    check(open(tmp, 'rb').read() == sh_host, 'SH.COPY (FAT, USB3) differs on the host')
    fsck = subprocess.run(['fsck.vfat', '-n', fimg], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    check(fsck.returncode == 0, 'fsck.vfat: ' + fsck.stdout.decode())
    return 'K36FS on a USB2 port (%s) + FAT32 on a USB3 port (%s) at once: written, verified on the host, both fscks clean' % (hs[0], ss[0])


def t_storage_big():
    """A 3 TiB stick (sparse image): READ CAPACITY(10) says 0xFFFFFFFF, so READ CAPACITY(16)
    is used; the GPT (backup header at the last LBA) and a K36FS partition placed beyond
    LBA 2^32 are read and written with READ(16)/WRITE(16); checked on the host."""
    path = os.path.join(W, 'big3t.img')
    if os.path.exists(path):
        os.unlink(path)
    sh('truncate', '-s', '3T', path)
    start = 5000000000 // 2048 * 2048                   # > 2^32 sectors (2 TiB), 1 MiB aligned like sgdisk
    part_mb = 24
    # Linux-filesystem type, not K36FS: a K36FS-typed partition would become the root fs
    sh('sgdisk', '-n', '1:%d:+%dM' % (start, part_mb), '-t', '1:8300', '-c', '1:far', path)
    vol = k36fs_stick('far.img', mb=part_mb, populate={'far.txt': b'beyond two tebibytes\n'}, label='far')
    with open(vol, 'rb') as fi, open(path, 'r+b') as fo:
        fo.seek(start * 512)
        fo.write(fi.read())
    g = boot('storage_big', drives=[(path, '')], devices=['usb-storage,bus=xhci.0,drive=ud0'])
    try:
        login_serial(g)
        check(g.seen(r'usb0: "QEMU QEMU HARDDISK", 3145728 MiB \(6442450944 x 512 bytes\)'), 'capacity not read with READ CAPACITY(16)')
        check(g.seen(r'usb0p1'), 'partition beyond 2 TiB not found')
        out = run(g, 'mount /dev/usb0p1 /mnt && cat /mnt/far.txt && echo far-write > /mnt/w.txt && cp /bin/sh /mnt/sh.copy && cmp /bin/sh /mnt/sh.copy && echo FARSAME; sync; umount /mnt')
        check('beyond two tebibytes' in out and 'FARSAME' in out, out)
    finally:
        g.quit()
    with open(path, 'rb') as fi, open(vol, 'wb') as fo:
        fi.seek(start * 512)
        fo.write(fi.read(part_mb * 1024 * 1024))
    os.unlink(path)
    ok, msg = k36fsck(vol)
    check(ok, 'fsck of the far partition: ' + msg)
    check(k36cat(vol, '/w.txt').strip() == b'far-write', 'w.txt on the host: %r' % k36cat(vol, '/w.txt'))
    sh_host = open(os.path.join(O, 'user-root', 'bin', 'sh'), 'rb').read()
    check(k36cat(vol, '/sh.copy') == sh_host, 'sh.copy beyond 2 TiB differs on the host')
    return '3 TiB stick: READ CAPACITY(16), GPT, K36FS partition at LBA %d read and written (READ/WRITE(16)), host check and fsck OK' % start


def t_root_on_usb():
    """No AHCI root disk: the K36FS partition on the stick becomes /."""
    img = gpt_root_stick('root-gpt.img')
    g = boot('root_on_usb', root_disk=False, xhci='nec-usb-xhci', no_ps2=True, drives=[(img, '')],
             devices=['usb-storage,bus=xhci.0,drive=ud0', 'usb-kbd,bus=xhci.0'])
    try:
        g.expect(r'login:', 120)
        check(g.seen(r'vfs: root: usb0p1 \(K36FS GPT partition\)'), 'root not on usb0p1')
        time.sleep(0.3)
        g.type('root\n'); g.expect(r'[Pp]assword:', 20); g.type('root\n'); g.expect(r'# $', 20)
        type_line(g, 'echo root-ok > /rootcheck; cat /rootcheck; sync')
        g.expect(r'\nroot-ok\r?\n', 10)
        g.expect(r'# $', 30)             # sync has finished: the data is on the stick
    finally:
        g.quit()
    part = img + '@1048576:%d' % os.path.getsize(os.path.join(O, 'k36fs.img'))
    check(k36cat(part, '/rootcheck').strip() == b'root-ok', 'file written to / not on the stick')
    return 'GPT stick with K36FS partition mounted as / (UTM config, USB keyboard login)'


def t_hubs():
    """Two hubs deep, keyboard and stick behind them; then the outer hub is unplugged with
    everything attached, and plugged in again."""
    payload = b'behind two hubs\n'
    img = k36fs_stick('k36-hub.img', populate={'h.txt': payload})
    devs = ['usb-hub,bus=xhci.0,port=1,id=h1', 'usb-hub,bus=xhci.0,port=1.1,id=h2',
            'usb-kbd,bus=xhci.0,port=1.1.1,id=hk', 'usb-storage,bus=xhci.0,port=1.1.2,drive=ud0,id=hs',
            'usb-mouse,bus=xhci.0,port=1.2']
    g = boot('hubs', drives=[(img, '')], devices=devs)
    try:
        login_serial(g)
        check(count_log(g, r'full-speed hub, 8 ports') == 2, 'two hubs not found')
        check(g.seen(r'usb 1-\d+\.1\.1: keyboard'), 'keyboard behind 2 hubs not bound')
        check(g.seen(r'usb 1-\d+\.1\.2: usb0'), 'stick behind 2 hubs not registered')
        type_line(g, 'echo typed-through-hubs')
        g.expect(r'\ntyped-through-hubs\r?\n', 10)
        out = run(g, 'mount /dev/usb0 /mnt && cat /mnt/h.txt && umount /mnt')
        check('behind two hubs' in out, out)
        out = run(g, 'lsusb -t')
        check(out.count('|__') >= 5, 'lsusb -t: %r' % out)
        base = stats(g)
        g.hmp('device_del h1')
        end = time.time() + 15
        while count_log(g, r'disconnected') < 5 and time.time() < end:
            time.sleep(0.2)
        check(count_log(g, r'disconnected') == 5, 'not everything behind the hub went away')
        time.sleep(1)
        after = stats(g)
        g.hmp('device_add usb-hub,bus=xhci.0,port=1,id=h1b')
        g.hmp('device_add usb-kbd,bus=xhci.0,port=1.3,id=hk2')
        end = time.time() + 15
        while count_log(g, r'keyboard \(boot') < 2 and time.time() < end:
            time.sleep(0.2)
        check(count_log(g, r'keyboard \(boot') == 2, 'keyboard behind re-plugged hub not bound')
        time.sleep(0.5)
        type_line(g, 'echo again-through-hub')
        g.expect(r'\nagain-through-hub\r?\n', 10)
        return 'tiers OK; hub unplug removed 5 devices; dma pages %d -> %d after unplug' % (base[0], after[0])
    finally:
        g.quit()


def wait_count(g, pattern, n, timeout):
    end = time.time() + timeout
    while count_log(g, pattern) < n and time.time() < end:
        time.sleep(0.05)
    return count_log(g, pattern) >= n


def t_hotplug_loops():
    """Keyboard, stick, and hub (with a keyboard behind it) unplugged/plugged LOOPS times each;
    the stick pulled during a read and during a write (also from behind a hub); afterwards
    DMA pages, device structs, device slots and the kernel's used memory are back at the
    baseline and the system still works."""
    data = os.urandom(4 * 1024 * 1024)
    img = k36fs_stick('k36-hot.img', mb=48, populate={'big.bin': data})
    # STICK: the driver's registration line (printed for a new name, a reused one and "same
    # stick again", which skips the partition rescan)
    KBD, DISC, STICK, HUBKBD = r'keyboard \(boot', r': disconnected', r': usb0: "QEMU', r'\.4: keyboard'
    # -blockdev, not -drive: QEMU deletes a -drive backend when its device is unplugged.
    g = boot('hotplug_loops', devices=['usb-kbd,bus=xhci.0,id=k0'],
             extra=['-blockdev', 'driver=file,filename=%s,node-name=ud0f' % img,
                    '-blockdev', 'driver=raw,file=ud0f,node-name=ud0'])

    def cycle(kind):
        k, d, st, hk = count_log(g, KBD), count_log(g, DISC), count_log(g, STICK), count_log(g, HUBKBD)
        if kind == 'kbd':
            out = g.hmp('device_add usb-kbd,bus=xhci.0,id=hk')
            check('rror' not in out, 'device_add: ' + out)
            check(wait_count(g, KBD, k + 1, 10), 'keyboard not bound')
            g.hmp('device_del hk')
            check(wait_count(g, DISC, d + 1, 10), 'keyboard removal not seen')
        elif kind == 'stick':
            out = g.hmp('device_add usb-storage,bus=xhci.0,drive=ud0,id=st,share-rw=on')
            check('rror' not in out, 'device_add: ' + out)
            check(wait_count(g, STICK, st + 1, 15), 'stick not registered')
            g.hmp('device_del st')
            check(wait_count(g, DISC, d + 1, 10), 'stick removal not seen')
        else:
            g.hmp('device_add usb-hub,bus=xhci.0,port=2,id=hb')
            g.hmp('device_add usb-kbd,bus=xhci.0,port=2.4,id=hbk')
            check(wait_count(g, HUBKBD, hk + 1, 15), 'keyboard behind the hub not bound')
            g.hmp('device_del hb')
            check(wait_count(g, DISC, d + 2, 10), 'hub removal not seen')

    try:
        login_serial(g)
        time.sleep(1)
        # One warm-up cycle of each kind: first-use allocations (heap growth, the usb0 block
        # device and its /dev node) belong to the baseline.
        for kind in ('kbd', 'stick', 'hub'):
            cycle(kind)
        time.sleep(1)
        base = stats(g)
        mem0 = mem_used_kib(g)
        res = {}
        for kind in ('kbd', 'stick', 'hub'):
            for i in range(LOOPS):
                cycle(kind)
            time.sleep(1)
            res[kind] = stats(g)
            check(res[kind] == base, '%s loop: (dma_pages, devices, slots) %s -> %s' % (kind, base, res[kind]))
        check(not g.seen(r'usb1:'), 'a new block device name was used instead of reusing usb0')
        mem1 = mem_used_kib(g)

        def plug_stick(where):
            n = count_log(g, STICK)
            if where == 'hub':
                g.hmp('device_add usb-hub,bus=xhci.0,port=2,id=hb')
                g.hmp('device_add usb-storage,bus=xhci.0,port=2.1,drive=ud0,id=st,share-rw=on')
            else:
                g.hmp('device_add usb-storage,bus=xhci.0,drive=ud0,id=st,share-rw=on')
            check(wait_count(g, STICK, n + 1, 15), 'stick not registered (%s)' % where)

        # 1. pulled during a read of the raw device and of a mounted file system
        plug_stick('root')
        run(g, 'mount -r /dev/usb0 /mnt')
        g.serial_send('cat /dev/usb0 /dev/usb0 /dev/usb0 /dev/usb0 /dev/usb0 /dev/usb0 > /dev/null; echo CPDONE $?\n')
        time.sleep(0.5)
        g.hmp('device_del st')
        m = g.expect(r'CPDONE (\d+)', 60)
        check(m.group(1) != '0', 'reading /dev/usb0 succeeded although the stick was pulled')
        check(g.seen(r'usb0: removed while mounted'), 'removal while mounted not reported')
        out = run(g, 'ls /mnt; cat /mnt/big.bin > /dev/null; echo LS $?')
        check('LS 1' in out, 'mounted filesystem after removal: %r' % out)
        out = run(g, 'umount /mnt; echo UM $?')
        check('UM 0' in out, 'umount after removal: %r' % out)
        # 2. pulled during a write (a copy onto the mounted stick), the stick behind a hub
        plug_stick('hub')
        out = run(g, 'mount /dev/usb0 /mnt && echo MOUNTED; mount | grep -c usb0')
        check('MOUNTED' in out and out.strip().endswith('1'), out)
        # a 32 MiB write (8 copies of big.bin into one file): several seconds over full speed
        pos = len(g.text())
        g.mark = pos
        g.serial_send('cat %s > /mnt/c1; sync; echo WRDONE\n' % ' '.join(['/mnt/big.bin'] * 8))
        g.expect(r'echo WRDONE', 30)                # the shell has the whole line (echoed)
        time.sleep(0.5)
        g.hmp('device_del hb')                      # the hub, with the stick behind it
        g.expect(r'\nWRDONE', 90)
        t = g.text()[pos:]
        check(0 <= t.find('usb0: removed') < t.rfind('\nWRDONE'), 'the write finished before the stick was pulled')
        time.sleep(1)
        # the journal cannot be written any more: umount reports EIO but must detach the fs
        out = run(g, 'umount /mnt; mount | grep -c usb0')
        check(out.strip().endswith('0'), 'still mounted after removal during a write: %r' % out)
        type_line(g, 'echo still-alive')
        g.expect(r'\nstill-alive\r?\n', 10)
        time.sleep(1)
        s4 = stats(g)
        check(s4 == base, 'after the pulls during I/O: %s -> %s' % (base, s4))
        # 3. the same stick again: journal recovery after the interrupted write, data intact
        plug_stick('root')
        out = run(g, 'mount /dev/usb0 /mnt && cmp /mnt/big.bin /mnt/big.bin && cat /mnt/big.bin | wc -c; umount /mnt')
        check(str(len(data)) in out, 'stick after the interrupted write: %r' % out)
        g.hmp('device_del st')
        check(wait_count(g, r'usb0: removed', count_log(g, r'usb0: removed') + 1, 10), 'final removal')
        time.sleep(1)
        s5 = stats(g)
        mem2 = mem_used_kib(g)
        check(s5 == base, 'at the end: %s -> %s' % (base, s5))
        check(mem1 - mem0 < 256 and mem2 - mem0 < 512, 'kernel memory used grows: %d -> %d -> %d KiB' % (mem0, mem1, mem2))
        check(not g.seen(r'(?i)panic'), 'panic')
    finally:
        g.quit()
    ok, msg = k36fsck(img)
    check(ok, 'stick fsck after the pull during a write: ' + msg)
    check(k36cat(img, '/big.bin') == data, 'big.bin damaged by the pull during a write')
    return ('%d keyboard, %d stick, %d hub+keyboard cycles: (dma_pages, devices, slots) stay %s, used memory %d -> %d -> %d KiB; '
            'pull during a read -> EIO, mounted fs gets EIO, umount OK; hub pulled during a write -> fs consistent (fsck), '
            'data intact' % (LOOPS, LOOPS, LOOPS, base, mem0, mem1, mem2))
    

def t_irq_modes():
    """MSI-X, MSI, INTx (through ACPI _PRT routing when available) and forced polling, on both
    controller models, with a keyboard and a stick."""
    payload = b'irq mode test\n'
    img = k36fs_stick('k36-irq.img', populate={'i.txt': payload})
    # qemu-xhci only has MSI-X (asking for MSI falls back to INTx); nec-usb-xhci (UTM's) has
    # MSI-X and MSI. INTx goes through the ACPI layer's irq_register_pci (_PRT routing);
    # without ACPI (acpi=off) it falls back to polling from the timer tick.
    cases = [('qemu-xhci', '', '', 'msi-x'), ('qemu-xhci', '', 'usb=poll', 'poll'),
             ('qemu-xhci', '', 'usb=msi', 'intx'),
             ('nec-usb-xhci', '', '', 'msi-x'), ('nec-usb-xhci', 'msix=off', '', 'msi'),
             ('nec-usb-xhci', 'msix=off,msi=off', '', 'intx'), ('nec-usb-xhci', '', 'usb=intx', 'intx'),
             ('nec-usb-xhci', '', 'usb=intx acpi=off', 'poll'), ('nec-usb-xhci', '', 'usb=poll', 'poll')]
    res = []
    for xhci, opts, cl, want in cases:
        disk = disk_with_cmdline(cl) if cl else None
        name = 'irq_%s_%s_%s' % (xhci, opts.replace(',', '_') or 'default', re.sub(r'[= ]', '_', cl) or 'auto')
        g = boot(name, xhci=xhci, xhci_opts=opts, disk=disk, drives=[(img, ',readonly=on')],
                 devices=['usb-kbd,bus=xhci.0', 'usb-storage,bus=xhci.0,drive=ud0'])
        try:
            login_serial(g)
            m = re.search(r'running, interrupts: (\S+)', g.text())
            check(m, 'no interrupt mode logged')
            mode = m.group(1)
            if want:
                check(mode == want, '%s %s %s: mode %s, want %s' % (xhci, opts, cl, mode, want))
            else:
                check(mode in ('intx', 'poll'), 'mode %s' % mode)
            type_line(g, 'echo typed-%s' % mode.replace('-', ''))
            g.expect(r'\ntyped-%s\r?\n' % mode.replace('-', ''), 10)
            out = run(g, 'mount -r /dev/usb0 /mnt && cat /mnt/i.txt; umount /mnt')
            check('irq mode test' in out, out)
            res.append('%s%s%s=%s' % (xhci, '(' + opts + ')' if opts else '', ' ' + cl if cl else '', mode))
        finally:
            g.quit()
    return ', '.join(res)


def t_misc_devices():
    """Mouse, tablet and unsupported devices (audio, serial, network) are enumerated, listed
    and left alone; the keyboard still works."""
    devs = ['usb-mouse,bus=xhci.0', 'usb-tablet,bus=xhci.0', 'usb-audio,bus=xhci.0,audiodev=snd0',
            'usb-serial,bus=xhci.0,chardev=c0', 'usb-net,bus=xhci.0,netdev=un0', 'usb-ccid,bus=xhci.0',
            'usb-kbd,bus=xhci.0']
    extra = ['-audiodev', 'none,id=snd0', '-chardev', 'file,id=c0,path=/dev/null', '-netdev', 'user,id=un0']
    g = boot('misc_devices', devices=devs, extra=extra, xhci_opts='p2=8,p3=8')
    try:
        login_serial(g)
        out = run(g, 'lsusb')
        n = len([l for l in out.splitlines() if l.startswith('Bus 001 Device') and 'Device 000' not in l])
        check(n == 7, 'lsusb shows %d devices: %r' % (n, out))
        check(out.count('driver -') == 6, 'unsupported devices: %r' % out)
        type_line(g, 'echo misc-ok')
        g.expect(r'\nmisc-ok\r?\n', 10)
        noload = count_log(g, r'no driver, left alone')
        return '7 devices (mouse, tablet, audio, serial, network, smart card, keyboard) listed, %d interfaces left alone, keyboard OK' % noload
    finally:
        g.quit()


def t_timeout():
    """A read that does not complete in time: QEMU's I/O throttling (block_set_io_throttle)
    holds a 64 KiB READ for ~30 s, longer than the 20 s transfer timeout. The timeout stops
    the endpoint (Stop Endpoint), Bulk-Only reset recovery runs, the read is retried and
    succeeds once the throttle is lifted; the stick works normally afterwards.
    (QEMU blkdebug "break" cannot be used: cancelling a suspended request blocks QEMU.)
    QEMU itself freezes while it cancels the throttled request (until it completes, a few
    seconds), which the guest sees as lost time, not as an error."""
    img = k36fs_stick('k36-to.img', populate={'ok.txt': b'fine\n'})
    g = boot('timeout', drives=[(img, '')], devices=['usb-storage,bus=xhci.0,drive=ud0'])
    try:
        login_serial(g)
        out = g.hmp('block_set_io_throttle ud0 0 2200 0 0 0 0')
        check('rror' not in out, 'block_set_io_throttle: ' + out)
        t0 = time.time()
        # two 64 KiB reads: the first passes the (empty) throttle bucket, the second waits ~30 s
        g.mark = len(g.text())
        g.serial_send('head -c 131072 /dev/usb0 | wc -c; echo RC $?\n')
        wait_log(g, r'transfer on endpoint 0x\w+ timed out, aborting it', 60)
        # QEMU's monitor answers once the cancelled request has completed
        end = time.time() + 60
        while time.time() < end:
            out = g.hmp('block_set_io_throttle ud0 0 0 0 0 0 0')
            if '(qemu)' in out:
                break
        m = g.expect(r'(\d+)\r?\nRC (\d+)', 120)
        took = time.time() - t0
        check(g.seen(r'Bulk-Only reset recovery'), 'no reset recovery')
        check(m.group(1) == '131072' and m.group(2) == '0', 'read after the timeout: %s bytes, rc %s' % (m.group(1), m.group(2)))
        g.expect(r'# $', 10)
        out = run(g, 'mount -r /dev/usb0 /mnt && cat /mnt/ok.txt; umount /mnt')
        check('fine' in out, 'stick unusable after the timeout: %r' % out)
        return 'held read: timeout after 20 s -> Stop Endpoint -> reset recovery -> retry OK (%.0f s); stick usable' % took
    finally:
        g.quit()


def t_errors():
    """Read errors injected under the stick (blkdebug): the SCSI error path (data-stage STALL,
    CSW, REQUEST SENSE, retries) reports EIO and the device keeps working."""
    img = k36fs_stick('k36-err.img', populate={'ok.txt': b'fine\n'})
    conf = os.path.join(W, 'blkdebug.conf')
    with open(conf, 'w') as f:
        f.write('[inject-error]\nevent = "read_aio"\nerrno = "5"\nsector = "40000"\nonce = "off"\n'
                '[inject-error]\nevent = "write_aio"\nerrno = "5"\nsector = "50000"\nonce = "off"\n')
    drive = 'if=none,id=ud0,format=raw,file=blkdebug:%s:%s' % (conf, img)
    g = boot('errors', drives=[drive], devices=['usb-storage,bus=xhci.0,drive=ud0'])
    try:
        login_serial(g)
        out = run(g, 'head -c 21000000 /dev/usb0 | wc -c; echo RC', 120)
        m = re.search(r'usb0: read error at LBA (\d+) \(\+\d+\): sense key (\w+)', g.text())
        check(m, 'no read error logged')
        check(re.search(r"error reading '/dev/usb0': Input/output error", g.text()), 'EIO not reported to the program')
        out = run(g, 'mount -r /dev/usb0 /mnt && cat /mnt/ok.txt; umount /mnt')
        check('fine' in out, 'stick unusable after errors: %r' % out)
        out = run(g, 'head -c 30000000 /dev/zero > /dev/usb0; echo WRC $?', 120)
        check('WRC 1' in out and g.seen(r'usb0: write error at LBA'), 'write error not reported: %r' % out)
        out = run(g, 'head -c 65536 /dev/usb0 | wc -c')
        check('65536' in out, 'stick unusable after write errors: %r' % out)
        return 'injected read error -> sense key %s at LBA %s -> EIO to the program; stick usable afterwards' % (m.group(2), m.group(1))
    finally:
        g.quit()


def t_usb_off():
    """usb=off: the controller is left alone (one log line), keyboards are not used."""
    disk = disk_with_cmdline('usb=off')
    g = boot('usb_off', disk=disk, devices=['usb-kbd,bus=xhci.0'])
    try:
        login_serial(g)
        check(g.seen(r'usb: disabled on the command line \(usb=off\)'), 'no usb=off message')
        check(not g.seen(r'xhci: bus'), 'controller touched')
        out = run(g, 'lsusb')
        check('no USB controller' in out, out)
        return 'controller ignored'
    finally:
        g.quit()


def t_kernel_shell():
    """No init program: the kernel shell fallback (no scheduler, no timer-tick hooks) with only
    a USB keyboard, in polling mode: keyboard_getchar polls the USB stack."""
    disk = disk_with_cmdline('init=/nonexistent usb=poll')
    g = boot('kernel_shell', disk=disk, root_disk=False, no_ps2=True, xhci='nec-usb-xhci',
             devices=['usb-kbd,bus=xhci.0'])
    try:
        g.expect(r'kern36.*> ', 90)
        time.sleep(0.5)
        type_line(g, 'echo kshell-typed')
        g.expect(r'kshell-typed\r?\n', 15)
        return 'kernel shell usable with a polled USB keyboard'
    finally:
        g.quit()


def t_no_controller():
    """No xHCI at all: nothing printed, no delay."""
    g = boot('no_controller', xhci=None)
    try:
        t0 = time.time()
        login_serial(g)
        txt = g.text()
        lines = [l for l in txt.splitlines() if re.search(r'\b(usb|xhci)\b', l, re.I)
                 and 'login' not in l and 'lsusb' not in l and not l.startswith('pci:')]
        check(not lines, 'output without a controller: %r' % lines)
        out = run(g, 'lsusb')
        check('no USB controller' in out, out)
        return 'silent; lsusb says no controller'
    finally:
        g.quit()


def t_report_protocol():
    """usbkbd=report: the boot keyboard is driven through its parsed report descriptor."""
    disk = disk_with_cmdline('usbkbd=report')
    g = boot('report_protocol', disk=disk, no_ps2=True, devices=['usb-kbd,bus=xhci.0', 'usb-tablet,bus=xhci.0'])
    try:
        g.expect(r'login:', 90)
        check(g.seen(r'keyboard \(report protocol, report ID 0: 6-key array, 0-key bitmap, 8 modifiers, LEDs\)'),
              'report descriptor not parsed as expected')
        time.sleep(0.3)
        g.type('root\n'); g.expect(r'[Pp]assword:', 20); g.type('root\n'); g.expect(r'# $', 20)
        type_line(g, 'echo Report-Mode OK!')
        g.expect(r'\nReport-Mode OK!\r?\n', 10)
        g.type('echo '); g.key('caps_lock'); g.type('x'); g.key('caps_lock'); g.type('y\n')
        g.expect(r'\nXy\r?\n', 10)
        return 'report-protocol keyboard parsed and typed'
    finally:
        g.quit()


TESTS = [('no_controller', t_no_controller), ('utm_keyboard', t_utm_keyboard),
         ('utm_keyboard_qemu', t_utm_keyboard_qemu), ('ps2_same_keys', t_ps2_same_keys),
         ('key_bytes', t_key_bytes), ('ps2_and_usb', t_ps2_and_usb),
         ('report_protocol', t_report_protocol), ('storage_k36fs_usb3', t_storage_k36fs_usb3),
         ('storage_fat_usb2', t_storage_fat_usb2), ('storage_cross', t_storage_cross), ('storage_4k', t_storage_4k),
         ('storage_big', t_storage_big), ('root_on_usb', t_root_on_usb),
         ('hubs', t_hubs), ('misc_devices', t_misc_devices), ('errors', t_errors), ('timeout', t_timeout),
         ('usb_off', t_usb_off), ('kernel_shell', t_kernel_shell), ('irq_modes', t_irq_modes),
         ('hotplug_loops', t_hotplug_loops)]


def main():
    global O, W, LOOPS
    args = sys.argv[1:]
    if '--loops' in args:
        i = args.index('--loops')
        LOOPS = int(args[i + 1])
        del args[i:i + 2]
    if not args:
        print(__doc__)
        return 2
    O = os.path.abspath(args[0])
    W = os.path.join(O, 'usbtest')
    os.makedirs(W, exist_ok=True)
    sel = args[1:] or [n for n, _ in TESTS]
    failed = 0
    for name, fn in TESTS:
        if name not in sel:
            continue
        t0 = time.time()
        try:
            msg = fn()
            print('PASS %-20s %5.1fs  %s' % (name, time.time() - t0, msg), flush=True)
        except Exception as e:
            failed += 1
            detail = str(e) if isinstance(e, (Fail, TimeoutError)) else traceback.format_exc()
            print('FAIL %-20s %5.1fs  %s' % (name, time.time() - t0, detail[-3000:]), flush=True)
    print('%d failed' % failed)
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
