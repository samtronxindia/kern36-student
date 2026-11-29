#!/usr/bin/env python3
"""run_perm_tests.py - milestone-4 tests that need a real console: login, su, passwd, sudo,
the account tools and the hostile-user checks from a shell, plus perm_test (the C test of
every kernel permission rule) run as root inside kern36.

    python3 user/tests/perm/run_perm_tests.py O_DIR

O_DIR must hold disk.img and a k36fs.img built with ROOTFS_EXTRA=O_DIR/perm-tests-root
(user/tests/perm/run.sh does all of that). Boots QEMU through user/tools/k36serial.py's
Guest class, types at the console over the serial port, and prints one PASS/FAIL line per
check and a summary. Exit status 0 only if everything passed."""
import os, re, sys, time
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', '..', 'tools'))
from k36serial import Guest   # noqa: E402

ANSI = re.compile(r'\x1b\[[0-9;?]*[A-Za-z]')
PROMPT = r'[$#] $'
results = []

def strip(s):
    return ANSI.sub('', s).replace('\r', '')

class T:
    def __init__(self, g):
        self.g = g

    def since(self, pos):
        return strip(self.g.text()[pos:])

    def run(self, cmd, until=PROMPT, timeout=60):
        """Type cmd, wait for `until`; return (ok, output since the command was sent)."""
        start = len(self.g.text())
        self.g.send(cmd)
        ok = self.g.expect(until, timeout)
        return ok, self.since(start)

    def check(self, name, ok, detail=''):
        results.append(bool(ok))
        print(('PASS ' if ok else 'FAIL ') + name + ('' if ok else '   ' + repr(detail[-500:])), flush=True)
        return ok

    def recover(self):
        self.g.type('\x03')
        time.sleep(0.5)
        self.g.send('')
        self.g.expect(PROMPT, 10)

    def cmd(self, name, cmd, want, unwanted=None, until=PROMPT, timeout=60):
        """Run cmd; PASS if regex want is in the output and unwanted (if any) is not."""
        ok, out = self.run(cmd, until, timeout)
        out = out.split('\n', 1)[1] if '\n' in out else ''     # drop the echoed command line
        good = ok and re.search(want, out) is not None and (unwanted is None or re.search(unwanted, out) is None)
        if not ok:
            self.recover()
        return self.check(name, good, out)

    def login(self, user, pw, expect_ok=True):
        self.g.expect(r'login: $', 90)
        start = len(self.g.text())
        self.g.send(user)
        if not self.g.expect(r'Password: ', 30):
            return False, self.since(start)
        self.g.send(pw)
        ok = self.g.expect(PROMPT if expect_ok else r'Login incorrect', 60)
        return ok, self.since(start)

def main():
    odir = sys.argv[1]
    os.environ.setdefault('K36_TIMEOUT', '60')
    g = Guest(odir)
    t = T(g)
    try:
        if not g.expect(r'login: $', 180):
            t.check('boot to a login prompt', False, strip(g.text()))
            return 1
        t.check('boot to a login prompt (init runs /bin/login)', True)

        # ---------------------------------------------------------------- login
        ok, out = t.login('student', 'wrong-password', expect_ok=False)
        t.check('login: wrong password refused', ok and 'Login incorrect' in out, out)
        t.check('login: password not echoed', 'wrong-password' not in out, out)
        t.check('login: failure logged to the kernel log', 'FAILED LOGIN' in out, out)
        start = len(g.text())
        g.expect(r'login: $', 30)
        g.send('nosuchuser')
        g.expect(r'Password: ', 30)
        g.send('whatever')
        ok = g.expect(r'Login incorrect', 30)
        t.check('login: unknown user refused the same way', ok, t.since(start))
        g.expect(r'login: $', 30)
        g.send('root')
        g.expect(r'Password: ', 30)
        g.send('student')
        g.expect(r'Login incorrect', 30)
        ok = g.expect(r'login: $', 30)          # three failures: login exits, init starts a new one
        t.check('login: after 3 failures init starts a fresh login', ok, t.since(start))
        ok, out = t.login('student', 'student')
        t.check('login: student logs in', ok, out)
        t.check('prompt: $ for a normal user', re.search(r'student@kern36:~\$ $', strip(g.text())) is not None,
                strip(g.text())[-200:])
        t.cmd('login: id after login', 'id', r'uid=1000\(student\) gid=1000\(student\) groups=1000\(student\),10\(wheel\)')
        t.cmd('login: environment and home', 'echo "$HOME $USER $LOGNAME $SHELL $PATH"; pwd',
              r'/home/student student student /bin/sh /bin:/sbin:/usr/bin\n/home/student')

        # ---------------------------------------------------------------- hostile user, from the shell
        t.cmd('shell: cat /etc/shadow denied', 'cat /etc/shadow', r'Permission denied', r'\$k36\$')
        t.cmd('shell: write /etc/passwd denied', 'echo x >> /etc/passwd', r'Permission denied')
        t.cmd('shell: create in /bin denied', 'touch /bin/evil', r'Permission denied')
        t.cmd('shell: kill init denied', 'kill -9 1', r'Operation not permitted')
        t.cmd('shell: halt denied', 'halt; echo rc=$?', r'rc=[1-9]')
        t.cmd('shell: chown denied', 'chown student /etc/passwd', r'Operation not permitted')
        t.cmd('shell: raw disk denied', 'hexdump -C /dev/ahci1 | head -1', r'Permission denied')
        t.cmd('shell: ls /root denied', 'ls /root', r'Permission denied')
        t.cmd('shell: stat shows owner names', "stat -c '%a %U %G' /etc/shadow /bin/sudo /tmp",
              r'600 root root\n4755 root root\n1777 root root')
        t.cmd('shell: ls -l shows names and setuid bit', 'ls -l /bin/sudo /bin/passwd /bin/su',
              r'-rwsr-xr-x 1 root root .*passwd[\s\S]*-rwsr-xr-x 1 root root .*su[\s\S]*-rwsr-xr-x 1 root root .*sudo')
        t.cmd('shell: ps -u shows users', 'ps -u', r'root +1 [\s\S]*student +\d+ ')
        t.cmd('shell: groups', 'groups; groups root', r'student wheel\nroot : root')
        t.cmd('shell: perm_test refuses to run as a user', '/tests/perm/perm_test', r'run me as root')

        # ---------------------------------------------------------------- chmod / chown / chgrp
        t.cmd('chmod: symbolic and octal', 'touch f; chmod u=rw,go= f; stat -c %a f; chmod 4755 f; ls -l f',
              r'600\n-rwsr-xr-x 1 student student')
        t.cmd('chgrp: to own group wheel', 'chgrp wheel f && stat -c %G f', r'(?m)^wheel$')
        t.cmd('chgrp: to a foreign group refused', 'chgrp root f', r'Operation not permitted')
        t.cmd('chown: giving a file away refused', 'chown root f', r'Operation not permitted')
        t.cmd('umask: applied at create', 'umask 027; rm -f g; touch g; mkdir dd; stat -c %a g dd; umask 022',
              r'640\n750')

        # ---------------------------------------------------------------- sudo
        t.cmd('sudo -l lists the wheel rule', 'sudo -l', r'permit persist :wheel as ANY cmd ANY')
        ok, out = t.run('sudo -k; sudo id -u', r'password for student: ')
        t.check('sudo: asks for the CALLER\'s password', ok, out)
        ok, out = t.run('wrong1', r'Sorry, try again\.[\s\S]*password for student: ')
        t.check('sudo: wrong password -> try again', ok and 'wrong1' not in out, out)
        t.check('sudo: failed attempt logged to the kernel log', 'incorrect password attempt 1 of 3' in out, out)
        ok, out = t.run('student')
        t.check('sudo: right password runs the command as root', ok and re.search(r'^0$', out, re.M), out)
        t.cmd('sudo: persist - no password within 5 minutes', 'sudo id -u', r'(?m)^0$', r'password for')
        t.cmd('sudo -u: run as another user', 'sudo -u nobody id -u', r'(?m)^65534$', r'password for')
        t.cmd('sudo: sanitised environment', 'FOO=bar ENV=/tmp/evil IFS=x sudo env',
              r'SUDO_USER=student[\s\S]*', r'FOO=bar|ENV=/tmp/evil|IFS=x')
        t.cmd('sudo: SUDO_* and target variables set', 'sudo env | sort',
              r'HOME=/root\nLOGNAME=root\nPATH=/bin:/sbin:/usr/bin\nSHELL=/bin/sh\nSUDO_COMMAND=/bin/env\nSUDO_GID=1000\nSUDO_UID=1000\nSUDO_USER=student\nTERM=\S+\nUSER=root')
        t.cmd('sudo: safe PATH (a planted ./id is not used)', 'printf "#!/bin/sh\\necho EVIL\\n" > id; chmod 755 id; PATH=.:$PATH sudo id -u',
              r'(?m)^0$', r'EVIL')
        t.cmd('sudo: closes extra descriptors', 'sudo sh -c "echo hi >&5" 5>/tmp/fd5; echo rc=$?', r'rc=[1-9]')
        ok, out = t.run('sudo -i', r'# $')
        t.check('sudo -i: root login shell with # prompt', ok, out)
        t.cmd('sudo -i: in root\'s home, SUDO_USER set', 'pwd; echo $SUDO_USER; id -u', r'/root\nstudent\n0')
        t.cmd('sudo -i: exit back to student', 'exit', r'\$ $')
        t.cmd('sudo -s COMMAND', 'sudo -s id -un', r'(?m)^root$')
        t.cmd('sudo -k forgets the ticket; -n then fails', 'sudo -k; sudo -n id', r'a password is required')
        ok, out = t.run('sudo id -u', r'password for student: ')
        t.check('sudo: asks again after -k', ok, out)
        g.type('\x03')                                   # Ctrl+C at the password prompt
        ok = g.expect(PROMPT, 20)
        t.check('sudo: Ctrl+C at the password prompt aborts', ok, t.since(len(g.text()) - 300))
        ok, out = t.run('echo visible-again')
        t.check('sudo: echo restored after Ctrl+C', ok and re.search(r'echo visible-again[\s\S]*\nvisible-again', out), out)
        start = len(g.text())
        ok, out = t.run('sudo -k; sudo id', r'password for student: ')
        for k in range(3):
            g.send('bad%d' % k)
            if k < 2: ok = ok and g.expect(r'Sorry, try again\.[\s\S]*password for student: ', 30)
        ok = ok and g.expect(r'3 incorrect password attempts', 60) and g.expect(PROMPT, 30)
        out = t.since(start)
        t.check('sudo: gives up after 3 wrong passwords and logs it', ok and 'giving up' in out, out)

        # policy changes (written as root through su, which also tests su)
        conf = ('permit persist :wheel\\n'
                'deny :wheel cmd /bin/cat\\n'
                'deny :wheel cmd /bin/echo\\n'
                'permit nopass student as root cmd /bin/id\\n'
                'permit nopass student cmd /bin/echo args hello\\n'
                'deny student as nobody\\n')
        t.cmd('su -c: wrong root password refused', "su -c 'id -u'", r'Password: ', None, r'Password: ')
        ok, out = t.run('student', r'Authentication failure[\s\S]*\$ $')
        t.check('su: authentication failure (and logged)', ok and 'FAILED su from student' in out, out)
        ok, out = t.run("printf '%s' > /tmp/c1; su -c 'cp /tmp/c1 /etc/sudo.conf; id -u'" % conf, r'Password: ')
        ok, out = t.run('root')
        t.check('su -c with root\'s password', ok and re.search(r'(?m)^0$', out), out)
        ok, out = t.run('sudo -k; sudo cat /etc/hostname')
        t.check('sudo: deny rule (last match wins over permit)',
                ok and "not allowed to run '/bin/cat /etc/hostname'" in out and 'password for' not in out, out)
        t.check('sudo: refusal logged to the kernel log', 'command NOT allowed: /bin/cat /etc/hostname' in out, out)
        t.cmd('sudo: nopass rule', 'sudo -k; sudo id -u', r'(?m)^0$', r'password for')
        t.cmd('sudo: cmd with exact args allowed', 'sudo echo hello', r'(?m)^hello$', r'password for')
        t.cmd('sudo: cmd with other args denied', 'sudo echo bye', r'not allowed')
        t.cmd('sudo: "as" restriction (deny as nobody)', 'sudo -u nobody id', r'not allowed')
        ok, out = t.run("su -c 'chmod 666 /etc/sudo.conf'", r'Password: ')
        ok, out = t.run('root')
        t.cmd('sudo: refuses a world-writable sudo.conf', 'sudo id', r'writable by group or others')
        ok, out = t.run("su -c 'chmod 644 /etc/sudo.conf; chown student /etc/sudo.conf'", r'Password: ')
        ok, out = t.run('root')
        t.cmd('sudo: refuses a sudo.conf not owned by root', 'sudo id', r'not owned by root')
        ok, out = t.run("su -c 'chown root /etc/sudo.conf; echo bogus >> /etc/sudo.conf'", r'Password: ')
        ok, out = t.run('root')
        t.cmd('sudo: refuses on a syntax error', 'sudo id', r"sudo.conf:7: expected 'permit' or 'deny'")
        ok, out = t.run("su -c 'printf \"permit persist :wheel\\n\" > /etc/sudo.conf'", r'Password: ')
        ok, out = t.run('root')
        t.cmd('sudo: default policy restored', 'sudo -l', r'permit persist :wheel', r'nopass')

        # ---------------------------------------------------------------- su
        ok, out = t.run('su - root', r'Password: ')
        ok, out = t.run('root', r'# $')
        t.check('su - root: login shell as root', ok, out)
        t.cmd('su -: root environment and home', 'pwd; echo $USER $HOME; id -u', r'/root\nroot /root\n0')
        t.cmd('root: su to student needs no password', 'su student -c "id -un"', r'(?m)^student$', r'Password')

        # ---------------------------------------------------------------- account tools (as root)
        t.cmd('useradd -m -G wheel alice', 'useradd -m -G wheel -c Alice alice && id alice',
              r'uid=1001\(alice\) gid=1001\(alice\) groups=1001\(alice\),10\(wheel\)')
        t.cmd('useradd: home directory owned by the user', "stat -c '%U %G %a' /home/alice", r'alice alice 750')
        t.cmd('useradd: shadow entry locked, file still 0600', "grep alice /etc/shadow; stat -c '%a %U' /etc/shadow",
              r'alice:!:[\s\S]*600 root')
        ok, out = t.run('passwd alice', r'New password: ')
        ok, out = t.run('alicepw1', r'Retype new password: ')
        ok, out = t.run('alicepw1')
        t.check('passwd (root) sets alice\'s password without the old one', ok and 'updated successfully' in out, out)
        t.cmd('useradd: duplicate refused', 'useradd alice', r"user 'alice' already exists")
        t.cmd('useradd: bad name refused', 'useradd "x:0:0"', r'invalid user name')
        t.cmd('groupadd devs; usermod -aG devs student', 'groupadd devs && usermod -aG devs student && groups student',
              r'student : student wheel devs')
        t.cmd('usermod -G replaces the list', 'usermod -G wheel student && groups student', r'student : student wheel\n')
        t.cmd('account files stay well-formed', 'grep -c : /etc/passwd /etc/group /etc/shadow; ls /etc/.pwd.lock',
              r'No such file')
        t.cmd('exit root shell', 'exit', r'\$ $')
        ok, out = t.run('su - alice', r'Password: ')
        ok, out = t.run('alicepw1', r'\$ $')
        t.check('su - alice with the new password', ok, out)
        t.cmd('alice: id and home', 'id -un; pwd', r'alice\n/home/alice')
        t.cmd('alice cannot read student\'s home (0750)', 'ls /home/student', r'Permission denied')
        t.cmd('back to student', 'exit', r'\$ $')

        # ---------------------------------------------------------------- passwd as a user
        ok, out = t.run('passwd', r'Current password: ')
        ok, out = t.run('student', r'New password: ')
        ok, out = t.run('abc', r'Retype new password: ')
        ok, out = t.run('abc')
        t.check('passwd: weak password refused', ok and 'too weak' in out, out)
        ok, out = t.run('passwd', r'Current password: ')
        ok, out = t.run('student', r'New password: ')
        ok, out = t.run('newpass123', r'Retype new password: ')
        ok, out = t.run('different1')
        t.check('passwd: mismatch refused', ok and 'do not match' in out, out)
        ok, out = t.run('passwd', r'Current password: ')
        ok, out = t.run('wrongold')
        t.check('passwd: wrong current password refused', ok and 'wrong password' in out, out)
        t.cmd('passwd: cannot change another user\'s password', 'passwd alice', r'may not change the password of another user')
        ok, out = t.run('passwd', r'Current password: ')
        ok, out = t.run('student', r'New password: ')
        ok, out = t.run('newpass123', r'Retype new password: ')
        ok, out = t.run('newpass123')
        t.check('passwd: student changes own password', ok and 'updated successfully' in out, out)
        t.cmd('passwd: /etc/shadow still root 0600', "stat -c '%a %U %G' /etc/shadow", r'600 root root')
        t.cmd('logout', 'exit', r'login: $', until=r'login: $')
        ok, out = t.login('student', 'student', expect_ok=False)
        t.check('login: old password no longer works', ok, out)
        ok, out = t.login('student', 'newpass123')
        t.check('login: new password works', ok, out)
        ok, out = t.run('sudo -k; sudo id -u', r'password for student: ')
        ok, out = t.run('newpass123')
        t.check('sudo: accepts the new password', ok and re.search(r'(?m)^0$', out), out)

        # ---------------------------------------------------------------- root runs the C tests
        ok, out = t.run('sudo -i', r'# $')
        t.check('prompt: # for root', ok, out)
        ok, out = t.run('/tests/perm/perm_test > /tmp/perm.log 2>&1; tail -1 /tmp/perm.log; grep ^FAIL /tmp/perm.log',
                        r'PERMTEST SUMMARY[^\n]*\n[\s\S]*# $', timeout=600)
        m = re.search(r'PERMTEST SUMMARY pass=(\d+) fail=(\d+)', out)
        t.check('perm_test (C, %s checks) all pass' % (m.group(1) if m else '?'), ok and m and m.group(2) == '0', out)
        if m:
            print('      perm_test: %s passed, %s failed' % (m.group(1), m.group(2)))
        t.cmd('userdel -r alice', 'userdel -r alice; id alice; ls /home', r"no such user[\s\S]*student", r'(?m)^alice$')
        ok, out = t.run('passwd student', r'New password: ')
        ok, out = t.run('student', r'Retype new password: ')
        ok, out = t.run('student')
        t.check('passwd (root) restores student', ok and 'updated' in out, out)
        start = len(g.text())
        g.send('halt')
        ok = g.expect(r'going down for halt[\s\S]*syncing disks', 60)
        t.check('halt as root shuts down cleanly', ok, t.since(start))
        time.sleep(2)
    finally:
        g.quit()
    n, f = len(results), results.count(False)
    print('PERM SHELL TESTS: %d checks, %d passed, %d failed' % (n, n - f, f))
    return 1 if f else 0

if __name__ == '__main__':
    sys.exit(main())
