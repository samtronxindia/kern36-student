#!/usr/bin/env python3
"""journal_crash_demo.py - io-journal-crash: pull the plug on kern36 and watch the journal
bring the files back (OSTEP chapter 42, crash consistency). HOST side: run on the build
machine, not in kern36.

    python3 kernel/tests/observe-iosync/journal_crash_demo.py O_DIR [--keep]

O_DIR is a finished build (make, make fsimage ROOTFS_EXTRA=<ios-root>, which holds
/ios/io-fsync). The script works on a COPY of the two disk images, so O_DIR is not changed.

  1. boot kern36, log in as root
  2. write 5 small files, each followed by fsync (so each is a committed journal
     transaction, but NOT yet checkpointed to its home location), then one more file
     without fsync (its transaction is still in memory)
  3. kill QEMU at once: no shutdown, no unmount, as if the power failed
  4. fsck.k36fs (read-only) on the image: it reports the committed transactions the
     journal still holds
  5. boot again: the kernel prints "k36fs: replaying N journal transaction(s)" while
     mounting; list the files, read them back
  6. shut down cleanly and run fsck again: the filesystem is clean

It prints the story, and exits 0 only if the fsynced files are all there and complete,
the log line appeared with N >= 1 and fsck is clean at the end. The file written without
fsync may or may not be there (the program says which): that is the point of fsync.
The replay itself is the kernel's own (reference) recovery; this script only looks at
its result."""
import os, re, shutil, subprocess, sys, tempfile, time
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', '..', '..', 'user', 'tools'))
from k36serial import Guest   # noqa: E402

ANSI = re.compile(r'\x1b\[[0-9;?]*[A-Za-z]')
PROMPT = r'[$#] $'
NFILES = 5


def strip(s):
    return ANSI.sub('', s).replace('\r', '')


def login(g):
    if not g.expect(r'login: $', 180):
        return False
    g.send('root')
    g.expect(r'Password: ', 30)
    g.send('root')
    return g.expect(PROMPT, 60)


def run(g, cmd, timeout=60):
    start = len(g.text())
    g.send(cmd)
    g.expect(PROMPT, timeout)
    out = strip(g.text()[start:])
    out = out.split('\n', 1)[1] if '\n' in out else ''
    return re.sub(r'[^\n]*' + PROMPT.replace('$', '') + r'\s*$', '', out)


def say(s):
    print(s, flush=True)


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    src = sys.argv[1]
    keep = '--keep' in sys.argv
    work = tempfile.mkdtemp(prefix='k36-crashdemo-')
    for f in ('disk.img', 'k36fs.img'):
        subprocess.run(['cp', '--sparse=always', os.path.join(src, f), os.path.join(work, f)], check=True)
    fsck = os.path.join(src, 'host', 'fsck.k36fs')
    ok = True
    try:
        say('== 1. boot kern36 and write files')
        g = Guest(work)
        if not login(g):
            say('FAIL could not log in')
            return 1
        out = run(g, '/ios/io-fsync -n %d /root/precious' % NFILES)
        say(out.strip())
        out = run(g, 'echo "I was never fsynced" > /root/unsynced.txt; echo wrote /root/unsynced.txt')
        say(out.strip())
        say('== 2. pull the plug (kill QEMU: no sync, no unmount)')
        g.qemu.kill()
        g.qemu.wait()
        time.sleep(0.5)

        say('== 3. what is on the disk now (fsck.k36fs, read-only)')
        r = subprocess.run([fsck, os.path.join(work, 'k36fs.img')], capture_output=True, text=True)
        say((r.stdout + r.stderr).strip())

        say('== 4. boot again: the kernel replays the journal while mounting')
        g = Guest(work)
        if not login(g):
            say('FAIL could not log in after the crash')
            return 1
        boot = strip(g.text())
        m = re.search(r'k36fs: replaying ([0-9]+) journal transaction', boot)
        for line in boot.split('\n'):
            if 'k36fs:' in line or 'vfs: root' in line:
                say('  ' + line.strip())
        if not m or int(m.group(1)) < 1:
            say('FAIL no "replaying N journal transactions" line at mount')
            ok = False
        else:
            say('  -> %s transaction(s) replayed' % m.group(1))
        say('== 5. are the files there?')
        out = run(g, 'ls /root/precious.* /root/unsynced.txt; cat /root/precious.*')
        say(out.strip())
        for i in range(NFILES):
            if ('file %d: written, then made durable with fsync' % i) not in out:
                say('FAIL precious.%d is missing or incomplete' % i)
                ok = False
        if '/root/unsynced.txt' in out and 'No such file' not in out:
            say('(the file written without fsync happened to survive: it was committed with a later transaction)')
        else:
            say('(the file written without fsync is gone: its change was only in memory; fsync is what makes a write survive)')
        run(g, 'rm -f /root/precious.* /root/unsynced.txt; sync')
        g.send('poweroff')
        time.sleep(4)
        g.quit()
        say('== 6. fsck after a clean shutdown')
        r = subprocess.run([fsck, os.path.join(work, 'k36fs.img')], capture_output=True, text=True)
        say((r.stdout + r.stderr).strip())
        if r.returncode != 0 or 'clean' not in r.stdout + r.stderr:
            say('FAIL fsck is not clean')
            ok = False
    finally:
        if not keep:
            shutil.rmtree(work, ignore_errors=True)
        else:
            say('images kept in ' + work)
    say(('PASS' if ok else 'FAIL') + ' io-journal-crash: files survive a crash through the journal')
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
