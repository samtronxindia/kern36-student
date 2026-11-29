#!/usr/bin/env python3
"""vi_eof.py VI - end of input must never make vi write the file (host test; needs a pty).

Runs VI on a pseudo-terminal, types a change, then hangs the terminal up (the master closes,
the child's read fails with EIO, which vi treats as end of input). Expected: with unsaved
changes vi exits 1 and the file is not written; with none it exits 0 and nothing is written.
Used by `make -C user test` (test-utils); prints PASS/FAIL lines, exit status 0 if all pass."""
import os, pty, signal, sys, tempfile, time

vi = os.path.abspath(sys.argv[1])
bad = 0

def run(keys, path):
    pid, fd = pty.fork()
    if pid == 0:
        signal.signal(signal.SIGHUP, signal.SIG_IGN)       # inherited by vi: it must see the EIO
        os.execv(vi, [vi, path])
    time.sleep(0.4)
    if keys: os.write(fd, keys); time.sleep(0.4)
    os.close(fd)
    _, st = os.waitpid(pid, 0)
    return os.waitstatus_to_exitcode(st)

def check(desc, cond):
    global bad
    print(("PASS: " if cond else "FAIL: ") + desc)
    bad += not cond

d = tempfile.mkdtemp()
p = os.path.join(d, 'f')
open(p, 'w').write('orig\n')
rc = run(b'ihello \x1b', p)
check('input ends with unsaved changes: exit status 1', rc == 1)
check('  ... and the file is not written', open(p).read() == 'orig\n')
rc = run(b'', p)
check('input ends with no changes: exit status 0', rc == 0)
check('  ... and the file is untouched', open(p).read() == 'orig\n')
n = os.path.join(d, 'new')
rc = run(b'ihello\x1b', n)
check('new file, unsaved: exit 1 and no file created', rc == 1 and not os.path.exists(n))
for f in os.listdir(d): os.unlink(os.path.join(d, f))
os.rmdir(d)
print('vi end-of-input tests: %d failed' % bad)
sys.exit(1 if bad else 0)
