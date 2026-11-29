"""gradelib - the kern36 lab autograder engine and the API that lab tests are written in.

A lab's tests live in labs/labN/tests/tests.py (shipped to students) and, for grading only,
labs/labN/hidden/tests.py. Each file is plain Python that imports from this module:

    from gradelib import *

    LAB_TITLE = "Hello, kern36"
    SUBMIT = ["user/labs/bits.c", "labs/lab1/answers.txt"]    # what students hand in

    @test("bits 12 (decimal)", points=10, run="bits 12", needs=["bits"])
    def _(c):
        c.r.expect_exit(0)
        c.r.expect_stdout("12 = 12 = 0x0000000c = 0b...\\n...")

Kinds of test (all in one lab file, any mix):
  run="CMD" or run=[...]   CMD runs inside kern36 under /bin/sh -c, with a time limit, stdin
                           from `stdin=`, stdout/stderr/exit status captured (c.r, c.rs).
  sh="COMMANDS"            shell lines run directly by the test init; their console output
                           (and kernel messages) between the test's markers is c.console.
  host=True                no guest at all: check(c) runs on the build machine (c.root, c.O,
                           c.sh(cmd) -> CompletedProcess).
Tests in the same `group` share ONE boot of QEMU (default group "main", plain kernel command
line). group("fifo", cmdline="sched=fifo") declares another boot. Groups boot in parallel.
program("labs/lab2/tests/bigout.c") compiles a helper with k36-cc into /grade/bin (on PATH);
guest_file("/grade/data/x", "text") puts a file on the image.

A check function raises Fail("what was expected, what happened") (the expect_* helpers do
that) or returns normally (pass). Any other exception is reported as a grader error and the
test fails. The boot runs a generated init script (init=/grade/init-GROUP on the kernel
command line), so grading never depends on the login prompt or a root shell; when the script
ends, init exits and the kernel powers off.
"""
import json
import os
import re
import secrets
import shlex
import shutil
import subprocess
import sys
import threading
import time
import traceback

__all__ = ['test', 'group', 'program', 'guest_file', 'Fail', 'NotAttempted', 'Result', 'expect', 'diff_text']

# ---------------------------------------------------------------------------------------
# Registry (filled by exec'ing the lab's tests.py files)

class Fail(Exception):
    """A test failed. The message is shown to the student: say what was expected and what
    happened, and if possible what to look at."""


class NotAttempted(Fail):
    """The part this test grades is still the starter code (e.g. a stretch part nobody has
    started), detected cheaply. Reported as a failure with one calm line "LABEL: MESSAGE"
    (label "not attempted" by default, e.g. "not run" when the cause may also be a bug),
    without the test's hint."""

    def __init__(self, msg, label='not attempted'):
        Fail.__init__(self, msg)
        self.label = label


class TestDef:
    def __init__(self, **kw):
        self.__dict__.update(kw)


class GroupDef:
    def __init__(self, name, cmdline='', timeout=120, idle=25, mem='512M', hang_hint=None):
        self.name, self.cmdline, self.timeout, self.idle, self.mem = name, cmdline, timeout, idle, mem
        self.hang_hint = hang_hint


class Registry:
    def __init__(self):
        self.tests, self.groups, self.programs, self.files = [], {}, [], {}
        self.meta = {}
        self.hidden = False
        self.base = ''

    def reset_groups(self):
        self.groups['main'] = GroupDef('main')


REG = Registry()
REG.reset_groups()


def group(name, cmdline='', timeout=120, idle=25, mem='512M', hang_hint=None):
    """Declare a boot: tests with group=name share it. cmdline is appended to the kernel
    command line (after init=...). timeout: whole boot; idle: kill if the console is silent
    this long. hang_hint: shown when the boot hangs (e.g. which function to look at)."""
    REG.groups[name] = GroupDef(name, cmdline, timeout, idle, mem, hang_hint)
    return name


def program(src, name=None):
    """Compile a helper (path relative to the repository) with k36-cc into /grade/bin/NAME."""
    path = os.path.join(REG.base, src) if not os.path.isabs(src) else src
    REG.programs.append((path, name or os.path.splitext(os.path.basename(src))[0]))


def guest_file(path, content, mode=0o644):
    """Put a file on the guest's disk (absolute guest path; str or bytes)."""
    REG.files[path] = (content.encode() if isinstance(content, str) else content, mode)


def test(name, points=0, run=None, sh=None, host=False, stretch=False, group='main', timeout=10,
         stdin=None, allow_timeout=False, needs=(), hint=None, calls=False):
    """Decorator registering check(c) as a test. points count toward the 100 core points,
    or toward the bonus if stretch=True. needs: user/labs program names that must have
    compiled (otherwise the test fails with the compiler's errors). calls=True: each run=
    command is watched by the kernel (k36_watch, kernel/proc/watch.c) and Result.calls lists
    what every process image it started did (see Result.calls)."""
    def deco(fn):
        runs = [run] if isinstance(run, str) else list(run or [])
        ins = stdin if isinstance(stdin, list) else [stdin] * len(runs)
        REG.tests.append(TestDef(name=name, points=points, runs=runs, sh=sh, host=host,
                                 stretch=stretch, group=group, timeout=timeout, stdin=ins,
                                 allow_timeout=allow_timeout, needs=list(needs), hint=hint,
                                 calls=calls, check=fn, hidden=REG.hidden, idx=len(REG.tests) + 1))
        return fn
    return deco


# ---------------------------------------------------------------------------------------
# Results and expectations

def _show(s, limit=1200):
    if s is None:
        return '(nothing)'
    if s == '':
        return '(empty)'
    if len(s) > limit:
        s = s[:limit] + '\n... (%d more characters)' % (len(s) - limit)
    return '\n'.join('    | ' + l for l in s.split('\n'))


def diff_text(expected, got, limit=12):
    """A short line-by-line comparison for failure messages."""
    e, g = expected.split('\n'), got.split('\n')
    out = []
    for i in range(max(len(e), len(g))):
        a = e[i] if i < len(e) else '(no line)'
        b = g[i] if i < len(g) else '(no line)'
        if a != b:
            out.append('    line %d: expected %r\n             got      %r' % (i + 1, a, b))
            if len(out) >= limit:
                out.append('    ...')
                break
    return '\n'.join(out)


def expect(cond, msg):
    if not cond:
        raise Fail(msg)


SIGNAMES = {1: 'SIGHUP', 2: 'SIGINT', 3: 'SIGQUIT', 4: 'SIGILL', 5: 'SIGTRAP', 6: 'SIGABRT',
            7: 'SIGBUS', 8: 'SIGFPE', 9: 'SIGKILL', 11: 'SIGSEGV', 13: 'SIGPIPE', 14: 'SIGALRM',
            15: 'SIGTERM'}


class Result:
    """What one guest command did. stdout/stderr are str (latin-1 decoded)."""

    def __init__(self, cmd, status=0, exit=-1, sig=0, timeout=False, ms=0, stdout='', stderr='',
                 out_size=0, err_size=0, calls=None):
        self.cmd, self.status, self.exit, self.sig, self.timed_out, self.ms = cmd, status, exit, sig, timeout, ms
        self.stdout, self.stderr, self.out_size, self.err_size = stdout, stderr, out_size, err_size
        # calls=True tests: one dict per process image that ended while the command ran (in the
        # order they ended): pid, parent (the pid that forked it), end ('exec' or 'exit'),
        # name (the program), next (the program it exec'd, '' at exit), and the number of
        # pipe (pipe, pipe2), fork (fork, vfork) and dup (dup, dup2, dup3, F_DUPFD) calls it
        # made. None if the kernel could not watch the command (calls_error says why).
        self.calls, self.calls_error = None, None
        if calls is not None:
            self.calls = []
            for line in calls:
                kv = dict(w.split('=', 1) for w in line.split() if '=' in w)
                if line.startswith('watch '):
                    if 'error' in kv:
                        self.calls, self.calls_error = None, 'k36_watch failed with %s' % kv['error']
                        break
                    if int(kv.get('dropped', '0')):
                        self.calls_error = '%s records were lost (too many processes)' % kv['dropped']
                    continue
                rec = {'pid': int(kv.get('pid', 0)), 'parent': int(kv.get('parent', 0)),
                       'end': kv.get('end', ''), 'name': kv.get('name', ''), 'next': kv.get('next', '')}
                for k in ('pipe', 'fork', 'dup'):
                    rec[k] = int(kv.get(k, 0))
                self.calls.append(rec)

    def watched(self, prog):
        """For calls=True: (image, family) for the process image that ran `prog`, i.e. the
        first image named prog that was started by an exec of prog. family: the records of
        every process it forked (directly or not) and of anything its own pid exec'd later.
        image is None if prog was never exec'd (or the command was not watched)."""
        if not self.calls:
            return None, []
        image = None
        for i, r in enumerate(self.calls):
            if r['name'] == prog and any(q['pid'] == r['pid'] and q['end'] == 'exec' and q['next'] == prog
                                         for q in self.calls[:i]):
                image = r
                break
        if image is None:
            return None, []
        pids = {image['pid']}
        grew = True
        while grew:
            grew = False
            for r in self.calls:
                if r['parent'] in pids and r['pid'] not in pids:
                    pids.add(r['pid'])
                    grew = True
        k = self.calls.index(image)
        family = [r for i, r in enumerate(self.calls) if r['pid'] in pids and
                  (r['pid'] != image['pid'] or i > k)]
        return image, family

    @property
    def died_by(self):
        """Signal number that killed the command (directly, or as the shell's 128+N)."""
        if self.sig:
            return self.sig
        if self.exit is not None and 129 <= self.exit <= 159:
            return self.exit - 128
        return 0

    def describe(self):
        if self.timed_out:
            return 'did not finish within the time limit (killed after %.1f s)' % (self.ms / 1000)
        if self.died_by:
            return 'was killed by %s' % SIGNAMES.get(self.died_by, 'signal %d' % self.died_by)
        return 'exited with status %d' % self.exit

    def _ctx(self):
        return '`%s` %s' % (self.cmd, self.describe())

    def expect_exit(self, code, hint=None):
        if self.timed_out or self.sig or self.exit != code:
            raise Fail('`%s`: expected exit status %d, but it %s.%s%s' % (
                self.cmd, code, self.describe(), self._stderr_note(), ('\n  hint: ' + hint) if hint else ''))

    def expect_nonzero_exit(self, hint=None):
        if self.timed_out or self.died_by or self.exit == 0:
            raise Fail('`%s`: expected a non-zero exit status (failure), but it %s.%s' % (
                self.cmd, self.describe(), ('\n  hint: ' + hint) if hint else ''))

    def _stderr_note(self):
        return ('\n  its stderr was:\n' + _show(self.stderr, 600)) if self.stderr.strip() else ''

    def expect_stdout(self, text, hint=None):
        if self.stdout != text:
            msg = '`%s`: standard output is not what was expected.\n  expected:\n%s\n  got:\n%s\n  differences:\n%s' % (
                self.cmd, _show(text), _show(self.stdout), diff_text(text, self.stdout))
            if hint:
                msg += '\n  hint: ' + hint
            raise Fail(msg + self._stderr_note())

    def expect_in_stdout(self, text, hint=None):
        if text not in self.stdout:
            raise Fail('`%s`: expected %r in the standard output; got:\n%s%s' % (
                self.cmd, text, _show(self.stdout), ('\n  hint: ' + hint) if hint else ''))

    def expect_stderr_match(self, regex, hint=None):
        if not re.search(regex, self.stderr, re.M):
            raise Fail('`%s`: expected an error message on standard error matching /%s/; stderr was:\n%s%s' % (
                self.cmd, regex, _show(self.stderr), ('\n  hint: ' + hint) if hint else ''))

    def expect_empty_stderr(self, hint=None):
        if self.stderr:
            raise Fail('`%s`: expected nothing on standard error; got:\n%s%s' % (
                self.cmd, _show(self.stderr), ('\n  hint: ' + hint) if hint else ''))

    def expect_empty_stdout(self, hint=None):
        if self.stdout:
            raise Fail('`%s`: expected nothing on standard output; got:\n%s%s' % (
                self.cmd, _show(self.stdout), ('\n  hint: ' + hint) if hint else ''))


class Ctx:
    """What a check function receives."""

    def __init__(self, results=(), console='', log='', boot=None, root='', O=''):
        self.rs = list(results)
        self.r = self.rs[0] if self.rs else None
        self.console, self.log, self.boot, self.root, self.O = console, log, boot, root, O

    def sh(self, cmd, timeout=120):
        return subprocess.run(cmd, shell=True, cwd=self.root, capture_output=True, text=True,
                              timeout=timeout, errors='replace')


# ---------------------------------------------------------------------------------------
# QEMU

OVMF_CODE = '/usr/share/OVMF/OVMF_CODE_4M.fd'
OVMF_VARS = '/usr/share/OVMF/OVMF_VARS_4M.fd'
PANIC_RE = re.compile(rb'\*\*\* (KERNEL PANIC|CPU EXCEPTION)[^\n]*')
MAX_LOG = 16 << 20


class Qemu:
    """One headless QEMU (q35, OVMF, AHCI disks, serial console to a file). Always killed:
    by kill(), on timeouts, or when the Python process exits."""
    live = set()

    def __init__(self, obuild, disk, fsimg, workdir, mem='512M'):
        os.makedirs(workdir, exist_ok=True)
        self.log_path = os.path.join(workdir, 'console.log')
        vars_fd = os.path.join(workdir, 'OVMF_VARS.fd')
        shutil.copyfile(OVMF_VARS, vars_fd)
        cmd = ['qemu-system-x86_64', '-machine', 'q35', '-cpu', 'qemu64,+x2apic', '-m', mem,
               '-drive', 'if=pflash,format=raw,readonly=on,file=' + OVMF_CODE,
               '-drive', 'if=pflash,format=raw,file=' + vars_fd,
               '-drive', 'format=raw,file=' + disk,
               '-drive', 'format=raw,file=' + fsimg,
               '-net', 'none', '-no-reboot', '-display', 'none', '-monitor', 'none',
               '-serial', 'file:' + self.log_path]
        if os.path.exists('/dev/kvm') and os.access('/dev/kvm', os.W_OK) and os.environ.get('K36_KVM') == '1':
            cmd[1:1] = ['-accel', 'kvm']
        open(self.log_path, 'wb').close()
        self.proc = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                                     stderr=subprocess.PIPE, start_new_session=True)
        Qemu.live.add(self)
        self.t0 = time.time()

    def read(self):
        try:
            with open(self.log_path, 'rb') as f:
                return f.read()
        except OSError:
            return b''

    def text(self):
        return clean_console(self.read())

    def tail(self, n=15):
        lines = [l for l in self.text().split('\n') if l.strip() and not l.startswith('@@K36G')]
        return '\n'.join('    | ' + l[:200] for l in lines[-n:])

    def alive(self):
        return self.proc.poll() is None

    def kill(self):
        if self.proc.poll() is None:
            try:
                os.killpg(self.proc.pid, 9)
            except OSError:
                pass
            try:
                self.proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                pass
        Qemu.live.discard(self)

    def wait_for(self, regex, timeout):
        end = time.time() + timeout
        while time.time() < end:
            if regex.search(self.text()):
                return True
            if not self.alive():
                return bool(regex.search(self.text()))
            time.sleep(0.2)
        return False

    def run(self, done, timeout, idle):
        """Wait until the guest powers off, prints `done` (bytes), panics, goes silent for
        `idle` seconds, spews more than MAX_LOG bytes, or `timeout` passes. Returns the
        reason: done | poweroff | panic | idle | timeout | spew | qemu-error."""
        last_size, last_change = -1, time.time()
        reason = None
        while reason is None:
            time.sleep(0.1)
            size = os.path.getsize(self.log_path) if os.path.exists(self.log_path) else 0
            now = time.time()
            if size != last_size:
                last_size, last_change = size, now
            if not self.alive():
                data = self.read()
                if done in data:
                    reason = 'done'
                elif PANIC_RE.search(data):
                    reason = 'panic'
                else:
                    reason = 'poweroff' if self.proc.returncode == 0 else 'qemu-error'
                break
            if size > MAX_LOG:
                reason = 'spew'
            elif now - self.t0 > timeout:
                reason = 'timeout'
            elif now - last_change > idle:
                reason = 'idle'
            else:
                data = self.read() if size != getattr(self, '_scanned', -1) else None
                if data is not None:
                    self._scanned = size
                    if done in data:
                        # let init exit and the kernel power off (clean unmount), briefly
                        end = time.time() + 5
                        while self.alive() and time.time() < end:
                            time.sleep(0.05)
                        reason = 'done'
                    elif PANIC_RE.search(data):
                        time.sleep(1.0)          # the rest of the panic report
                        reason = 'panic'
        self.kill()
        self.elapsed = time.time() - self.t0
        return reason


def _kill_all():
    for q in list(Qemu.live):
        q.kill()


import atexit
atexit.register(_kill_all)


def clean_console(data):
    t = data.decode('latin-1')
    t = t.replace('\r\n', '\n').replace('\r', '')
    t = re.sub(r'\x1b\[[0-9;=?]*[A-Za-z]', '', t)     # ANSI escapes from the firmware/shell
    return t


# ---------------------------------------------------------------------------------------
# Building

class BuildError(Exception):
    pass


def sh(cmd, cwd, timeout=1800, env=None):
    return subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=timeout,
                          env=env, errors='replace')


def first_errors(text, n=25):
    lines = text.split('\n')
    idx = [i for i, l in enumerate(lines) if 'error' in l.lower() or 'undefined reference' in l]
    if idx:
        start = max(0, idx[0] - 3)
        lines = lines[start:start + n]
    else:
        lines = lines[-n:]
    return '\n'.join('    | ' + l for l in lines if l.strip())


class Build:
    """Builds the tree in O (kernel, loader, user programs, host tools, lab programs) and
    records what failed instead of stopping at the first problem."""

    def __init__(self, root, O, log):
        self.root, self.O, self.log = root, O, log
        self.kernel_error = None          # text, if the kernel/loader/libc/host tools failed
        self.prog_errors = {}             # user/labs program name -> compiler output
        self.prog_warnings = {}

    def run(self):
        j = '-j%d' % (os.cpu_count() or 2)
        t0 = time.time()
        r = sh(['make', '-s', j, 'O=' + self.O, 'kernel', 'loader'], self.root)
        if r.returncode != 0:
            self.kernel_error = 'the kernel did not compile:\n' + first_errors(r.stdout + r.stderr)
            return
        r = sh(['make', '-s', j, 'O=' + self.O, 'user', 'hosttools'], self.root)
        if r.returncode != 0:
            self.kernel_error = 'the user programs / C library / host tools did not compile:\n' + first_errors(r.stdout + r.stderr)
            return
        r = sh(['make', '-s', 'O=' + self.O, 'image', 'CMDLINE='], self.root)
        if r.returncode != 0:
            self.kernel_error = 'the boot disk image could not be made:\n' + first_errors(r.stdout + r.stderr)
            return
        self.build_lab_programs()
        self.log('build: done in %.1f s' % (time.time() - t0))

    def build_lab_programs(self):
        """user/labs/*.c, one at a time so that one broken program does not hide the others;
        a program that does not compile is removed from the image (no stale binary)."""
        bindir = os.path.join(self.O, 'labs-root', 'bin')
        os.makedirs(bindir, exist_ok=True)
        srcdir = os.path.join(self.root, 'user', 'labs')
        if not os.path.isdir(srcdir):
            return
        env = dict(os.environ, K36_BUILD=self.O)
        for f in sorted(os.listdir(srcdir)):
            if not f.endswith('.c'):
                continue
            name = f[:-2]
            out = os.path.join(bindir, name)
            src = os.path.join(srcdir, f)
            if os.path.exists(out) and os.path.getmtime(out) >= os.path.getmtime(src) and \
                    name not in self.prog_errors and os.path.exists(out + '.ok'):
                w = open(out + '.ok').read()
                if w:
                    self.prog_warnings[name] = w
                continue
            for p in (out, out + '.ok'):
                if os.path.exists(p):
                    os.unlink(p)
            r = sh([os.path.join(self.root, 'user', 'tools', 'k36-cc'), '-g', '-I' + srcdir, '-o', out, src],
                   self.root, env=env)
            text = (r.stdout + r.stderr).replace(self.root + '/', '')
            if r.returncode != 0 or not os.path.exists(out):
                self.prog_errors[name] = text
                if os.path.exists(out):
                    os.unlink(out)
            else:
                if 'warning:' in text:
                    self.prog_warnings[name] = text
                with open(out + '.ok', 'w') as fh:
                    fh.write(text if 'warning:' in text else '')

    def k36cc(self, src, out):
        env = dict(os.environ, K36_BUILD=self.O)
        r = sh([os.path.join(self.root, 'user', 'tools', 'k36-cc'), '-O2', '-o', out, src], self.root, env=env)
        if r.returncode != 0:
            raise BuildError('test program %s does not compile (grader problem, not yours):\n%s'
                             % (os.path.relpath(src, self.root), r.stdout + r.stderr))


# ---------------------------------------------------------------------------------------
# Running a lab

def q(s):
    return "'" + s.replace("'", "'\\''") + "'"


class LabRun:
    def __init__(self, root, O, lab, hidden=False, log=print, jobs=None):
        self.root, self.O, self.lab, self.hidden, self.log = root, os.path.abspath(O), lab, hidden, log
        self.work = os.path.join(self.O, 'grade', 'lab%d' % lab)
        self.jobs = jobs or int(os.environ.get('K36_GRADE_JOBS', '0')) or max(1, min(4, os.cpu_count() or 1))
        self.nonce = secrets.token_hex(4)
        self.results = []
        self.notes = []
        self.build = None
        self.boots = {}

    # -- loading
    def load(self):
        global REG
        REG = Registry()
        REG.reset_groups()
        g = globals()
        files = [os.path.join(self.root, 'labs', 'lab%d' % self.lab, 'tests', 'tests.py')]
        if self.hidden:
            hp = os.path.join(self.root, 'labs', 'lab%d' % self.lab, 'hidden', 'tests.py')
            if os.path.exists(hp):
                files.append(hp)
            else:
                self.notes.append('HIDDEN=1: no hidden tests in this tree (they are in the instructor tree only)')
        if not os.path.exists(files[0]):
            raise BuildError('lab %d has no tests (%s missing)' % (self.lab, os.path.relpath(files[0], self.root)))
        for i, f in enumerate(files):
            REG.hidden = i > 0
            REG.base = self.root
            mod = {'__file__': f, '__name__': 'lab%d_tests_%d' % (self.lab, i)}
            src = open(f).read()
            sys.modules['gradelib'] = sys.modules[__name__]
            exec(compile(src, f, 'exec'), mod)
            for k in ('LAB_TITLE', 'SUBMIT'):
                if k in mod and i == 0:
                    REG.meta[k] = mod[k]
        self.reg = REG
        g['REG'] = REG

    # -- staging
    def stage(self, build):
        stage = os.path.join(self.work, 'stage')
        if os.path.exists(stage):
            shutil.rmtree(stage)
        os.makedirs(os.path.join(stage, 'grade', 'bin'))
        os.makedirs(os.path.join(stage, 'grade', 'in'))
        for src in (os.path.join(self.root, 'rootfs'), os.path.join(self.O, 'user-root'),
                    os.path.join(self.O, 'labs-root')):
            if os.path.isdir(src):
                subprocess.run(['cp', '-a', src + '/.', stage + '/'], check=True)
        for f in os.listdir(os.path.join(stage, 'bin')) if os.path.isdir(os.path.join(stage, 'bin')) else []:
            if f.endswith('.ok'):
                os.unlink(os.path.join(stage, 'bin', f))
        gb = os.path.join(stage, 'grade', 'bin')
        build.k36cc(os.path.join(self.root, 'labs', 'tools', 'guest', 'k36run.c'), os.path.join(gb, 'k36run'))
        for src, name in self.reg.programs:
            build.k36cc(src, os.path.join(gb, name))
        for path, (data, mode) in self.reg.files.items():
            dst = os.path.join(stage, path.lstrip('/'))
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            with open(dst, 'wb') as fh:
                fh.write(data)
            os.chmod(dst, mode)
        # one init script per boot group
        for gname, gdef in self.reg.groups.items():
            tests = [t for t in self.reg.tests if t.group == gname and not t.host]
            if not tests:
                continue
            lines = ['#!/bin/sh', '# generated by labs/tools/gradelib.py: boot group %s of lab %d' % (gname, self.lab),
                     'PATH=/grade/bin:/bin:/sbin:/usr/bin; export PATH', 'HOME=/root; export HOME',
                     'mkdir -p /tmp/work; cd /tmp/work',
                     'echo "@@K36G %s S %s"' % (self.nonce, gname)]
            for t in tests:
                lines.append('echo "@@K36G %s B %d"' % (self.nonce, t.idx))
                if t.sh:
                    lines.append(t.sh)
                for k, cmd in enumerate(t.runs):
                    rid = '%d.%d' % (t.idx, k)
                    inp = '/dev/null'
                    if t.stdin[k] is not None:
                        inp = '/grade/in/' + rid
                        data = t.stdin[k].encode() if isinstance(t.stdin[k], str) else t.stdin[k]
                        with open(os.path.join(stage, 'grade', 'in', rid), 'wb') as fh:
                            fh.write(data)
                    lines.append('cd /tmp/work; /grade/bin/k36run -k %s -n %s -t %d -i %s%s %s'
                                 % (self.nonce, rid, t.timeout, inp, ' -w' if t.calls else '', q(cmd)))
                lines.append('echo "@@K36G %s F %d"' % (self.nonce, t.idx))
            lines.append('echo "@@K36G %s DONE"' % self.nonce)
            p = os.path.join(stage, 'grade', 'init-' + gname)
            with open(p, 'w') as fh:
                fh.write('\n'.join(lines) + '\n')
            os.chmod(p, 0o755)
        img = os.path.join(self.work, 'k36fs.img')
        if os.path.exists(img):
            os.unlink(img)
        with open(img, 'wb') as fh:
            fh.truncate(64 << 20)
        r = sh([os.path.join(self.O, 'host', 'mkfs.k36fs'), '-L', 'k36-root', '-d', stage, img], self.root)
        if r.returncode != 0:
            raise BuildError('mkfs.k36fs failed:\n' + r.stdout + r.stderr)
        self.fsimg = img

    # -- booting
    def boot_group(self, gdef):
        wd = os.path.join(self.work, 'boot-' + gdef.name)
        if os.path.exists(wd):
            shutil.rmtree(wd)
        os.makedirs(wd)
        disk = os.path.join(wd, 'disk.img')
        shutil.copyfile(os.path.join(self.O, 'disk.img'), disk)
        cfg = os.path.join(wd, 'kern36.cfg')
        with open(cfg, 'w') as fh:
            fh.write(('init=/grade/init-%s %s' % (gdef.name, gdef.cmdline)).strip() + '\n')
        r = sh(['mcopy', '-o', '-i', disk, cfg, '::/kern36.cfg'], wd)
        if r.returncode != 0:
            raise BuildError('mcopy failed: ' + r.stderr)
        fs = os.path.join(wd, 'k36fs.img')
        subprocess.run(['cp', '--sparse=always', self.fsimg, fs], check=True)
        vm = Qemu(self.O, disk, fs, wd, gdef.mem)
        reason = vm.run(('@@K36G %s DONE' % self.nonce).encode(), self.boot_budget(gdef), self.idle_limit(gdef))
        raw = vm.read()
        return {'reason': reason, 'log': clean_console(raw), 'elapsed': vm.elapsed, 'tail': vm.tail(15)}

    def boot_budget(self, gdef):
        """Seconds a boot may take: the group's timeout, but at least boot time plus the sum
        of the time limits of every command in it, so that hanging commands (each killed
        after its own limit) can never use up the time of the tests after them."""
        tests = [t for t in self.reg.tests if t.group == gdef.name and not t.host]
        return max(gdef.timeout, 60 + sum(t.timeout * max(1, len(t.runs)) for t in tests))

    def idle_limit(self, gdef):
        """Seconds of console silence before a boot is declared hung: the group's idle, but
        longer than any single command may legitimately run silently (k36run kills a
        command at its own limit and then prints)."""
        tests = [t for t in self.reg.tests if t.group == gdef.name and not t.host]
        return max([gdef.idle] + [t.timeout + 15 for t in tests])

    # -- parsing
    def parse(self, text):
        """-> dict test idx -> {'begun', 'finished', 'console', 'runs': {k: Result-ish dict}}"""
        tests = {}
        cur = None
        console = []
        pre = '@@K36G %s ' % self.nonce
        for line in text.split('\n'):
            pos = line.find(pre)
            if pos < 0:
                if cur is not None:
                    console.append(line)
                continue
            if pos > 0 and cur is not None:
                console.append(line[:pos])     # a message glued in front of the marker
            parts = line[pos + len(pre):].split(' ')
            kind = parts[0]
            if kind == 'B' and len(parts) > 1:
                cur = int(parts[1])
                console = []
                tests[cur] = {'begun': True, 'finished': False, 'runs': {}, 'console': ''}
            elif kind == 'F' and len(parts) > 1 and cur is not None:
                tests[cur]['finished'] = True
                tests[cur]['console'] = '\n'.join(console)
                cur = None
            elif kind in 'ROEZC' and len(parts) > 1 and cur is not None:
                rid = parts[1]
                k = int(rid.split('.')[1]) if '.' in rid else 0
                run = tests[cur]['runs'].setdefault(k, {'out': bytearray(), 'err': bytearray(), 'done': False, 'garbled': False})
                if kind == 'R':
                    for kv in parts[2:]:
                        if '=' in kv:
                            a, b = kv.split('=', 1)
                            try:
                                run[a] = int(b)
                            except ValueError:
                                pass
                elif kind in 'OE':
                    h = parts[2] if len(parts) > 2 else ''
                    try:
                        (run['out'] if kind == 'O' else run['err']).extend(bytes.fromhex(h))
                    except ValueError:
                        run['garbled'] = True
                elif kind == 'C':
                    try:
                        run.setdefault('calls', []).append(bytes.fromhex(parts[2] if len(parts) > 2 else '').decode('latin-1'))
                    except ValueError:
                        run['garbled'] = True
                elif kind == 'Z':
                    run['done'] = True
                    try:
                        run['out_size'], run['err_size'] = int(parts[2]), int(parts[3])
                    except (IndexError, ValueError):
                        pass
        if cur is not None:
            tests[cur]['console'] = '\n'.join(console)
        return tests

    # -- the whole thing
    def grade(self):
        t_start = time.time()
        os.makedirs(self.work, exist_ok=True)
        self.load()
        build = Build(self.root, self.O, self.log)
        self.log('grade: building in %s ...' % self.O)
        build.run()
        boots = {}
        if not build.kernel_error:
            self.stage(build)
            groups = [g for n, g in self.reg.groups.items()
                      if any(t.group == n and not t.host for t in self.reg.tests)]
            self.log('grade: %d boot(s) of kern36 in QEMU: %s' % (len(groups), ', '.join(g.name for g in groups)))
            lock = threading.Lock()

            def worker(gq):
                while True:
                    with lock:
                        if not gq:
                            return
                        g = gq.pop(0)
                    try:
                        boots[g.name] = self.boot_group(g)
                    except Exception as e:      # never let one boot kill the grader
                        boots[g.name] = {'reason': 'grader-error', 'log': '', 'elapsed': 0,
                                         'tail': '    | ' + str(e)}
            gq = list(groups)
            ths = [threading.Thread(target=worker, args=(gq,)) for _ in range(min(self.jobs, len(groups)) or 1)]
            for t in ths:
                t.start()
            for t in ths:
                t.join()
        parsed = {n: self.parse(b['log']) for n, b in boots.items()}
        for t in self.reg.tests:
            self.results.append(self.evaluate(t, build, boots, parsed))
        self.boots, self.build = boots, build
        self.elapsed = time.time() - t_start
        for name, w in sorted(build.prog_warnings.items()):
            self.notes.append('user/labs/%s.c compiles with warnings (it must compile without any):\n%s'
                              % (name, '\n'.join('    | ' + l for l in w.strip().split('\n')[:12])))
        return self.results

    def evaluate(self, t, build, boots, parsed):
        res = {'idx': t.idx, 'name': t.name, 'max': t.points, 'stretch': t.stretch, 'hidden': t.hidden,
               'passed': False, 'message': ''}
        try:
            if build.kernel_error and not t.host:
                raise Fail('not run: the build failed (the compiler errors are shown above the table)')
            for n in t.needs:
                if n in build.prog_errors:
                    raise Fail('user/labs/%s.c did not compile:\n%s' % (n, '\n'.join('    | ' + l for l in build.prog_errors[n].strip().split('\n')[:25])))
            if t.host:
                c = Ctx(root=self.root, O=self.O)
            else:
                b = boots.get(t.group)
                info = parsed.get(t.group, {}).get(t.idx)
                if not info or not info['finished'] or len(info['runs']) < len(t.runs) or \
                        any(not info['runs'][k].get('done') for k in range(len(t.runs))):
                    raise Fail(self.not_run_message(t, b, info))
                results = []
                for k, cmd in enumerate(t.runs):
                    rr = info['runs'][k]
                    results.append(Result(cmd, rr.get('status', 0), rr.get('exit', -1), rr.get('sig', 0),
                                          bool(rr.get('timeout', 0)), rr.get('ms', 0),
                                          bytes(rr['out']).decode('latin-1'), bytes(rr['err']).decode('latin-1'),
                                          rr.get('out_size', 0), rr.get('err_size', 0),
                                          rr.get('calls') if t.calls else None))
                    if results[-1].timed_out and not t.allow_timeout:
                        raise Fail('`%s` did not finish within %d s and was killed.%s' % (
                            cmd, t.timeout, ('\n  hint: ' + t.hint) if t.hint else '') + results[-1]._stderr_note())
                c = Ctx(results, info['console'], b['log'], b, self.root, self.O)
            t.check(c)
            res['passed'] = True
        except NotAttempted as e:
            res['message'] = '%s: %s' % (e.label, e)
        except Fail as e:
            res['message'] = str(e)
            if t.hint and 'hint:' not in res['message']:
                res['message'] += '\n  hint: ' + t.hint
        except Exception:
            res['message'] = 'grader error (please report):\n' + traceback.format_exc(limit=4)
        return res

    def not_run_message(self, t, b, info):
        g = self.reg.groups[t.group]
        if b is None:
            return 'this test could not run (no boot result)'
        why = {'panic': 'the kernel panicked', 'idle': 'the system stopped making progress (no console output for %d s)' % self.idle_limit(g),
               'timeout': 'the boot took longer than %d s' % self.boot_budget(g), 'spew': 'the console was flooded with output',
               'poweroff': 'the machine powered off or reset early (a triple fault looks like this)',
               'qemu-error': 'QEMU stopped with an error', 'grader-error': 'the grader could not boot QEMU',
               'done': 'the test did not report a result'}.get(b['reason'], b['reason'])
        where = 'before this test started' if not info else 'while this test was running'
        if info and t.runs:
            k = len([1 for v in info['runs'].values() if v.get('done')])
            if k < len(t.runs):
                where = 'while running `%s`' % t.runs[k]
        msg = '%s %s (boot "%s"%s).' % (why[0].upper() + why[1:], where, t.group,
                                       (', kernel command line: ' + g.cmdline) if g.cmdline else '')
        if g.hang_hint and b['reason'] in ('idle', 'timeout'):
            msg += '\n  hint: ' + g.hang_hint
        m = PANIC_RE.search(b['log'].encode('latin-1'))
        if m:
            msg += '\n  ' + m.group(0).decode('latin-1')
        msg += '\n  last console lines:\n' + b['tail']
        return msg

    # -- report
    def summary(self):
        core = [r for r in self.results if not r['stretch']]
        bonus = [r for r in self.results if r['stretch']]
        cmax = sum(r['max'] for r in core)
        cgot = sum(r['max'] for r in core if r['passed'])
        total = 100 if cmax and cgot == cmax else (int(100 * cgot / cmax) if cmax else 0)
        return {'lab': self.lab, 'title': self.reg.meta.get('LAB_TITLE', ''), 'total': total,
                'core_points': cgot, 'core_max': cmax,
                'bonus': sum(r['max'] for r in bonus if r['passed']), 'bonus_max': sum(r['max'] for r in bonus),
                'tests': self.results, 'elapsed': round(self.elapsed, 1), 'notes': self.notes,
                'boots': {n: {'reason': b['reason'], 'seconds': round(b['elapsed'], 1)} for n, b in self.boots.items()}}

    def report(self, out=sys.stdout, verbose=False):
        s = self.summary()
        w = out.write
        w('\nkern36 lab %d%s - %d tests, %d boot(s), %.0f s\n' % (
            self.lab, (': ' + s['title']) if s['title'] else '', len(self.results), len(self.boots), self.elapsed))
        w('-' * 78 + '\n')
        if self.build and self.build.kernel_error:
            w('BUILD FAILED: ' + self.build.kernel_error + '\n' + '-' * 78 + '\n')
        for r in self.results:
            tag = 'PASS' if r['passed'] else 'FAIL'
            kind = ' (bonus)' if r['stretch'] else ''
            hid = '[hidden] ' if r['hidden'] else ''
            w('%s %3d/%-3d %s%s%s\n' % (tag, r['max'] if r['passed'] else 0, r['max'], hid, r['name'], kind))
            if not r['passed'] and r['message']:
                for l in r['message'].rstrip().split('\n'):
                    w('             ' + l + '\n')
        w('-' * 78 + '\n')
        for n in self.notes:
            w('note: ' + n + '\n')
        for n, b in sorted(self.boots.items()):
            if b['reason'] != 'done' or verbose:
                w('boot "%s": %s after %.1f s (console log: %s)\n' % (
                    n, b['reason'], b['elapsed'], os.path.join(self.work, 'boot-' + n, 'console.log')))
        if s['core_max'] != 100 and not self.hidden:
            w('note: core tests add up to %d points (normalised to 100)\n' % s['core_max'])
        w('TOTAL: %d/100   BONUS: %d/%d\n' % (s['total'], s['bonus'], s['bonus_max']))
        with open(os.path.join(self.work, 'result.json'), 'w') as fh:
            json.dump(s, fh, indent=1)
        return s
