#!/usr/bin/env python3
"""updates_e2e.py - the published-update workflow of docs/updates.md, end to end, in QEMU.

    python3 tools/pkg/tests/updates_e2e.py WORK --keys DIR [--only student,lab,instructor]

Run from the INSTRUCTOR tree (the repository root), as root. DIR holds kern36-student.sec
and kern36-instructor.sec (k36pkg-repo keygen). WORK is a scratch directory (about 3 GB
during the run). What it does, with a web server on this machine standing in for the
course website (tools/pkg/tests/httpd.py; the guest reaches it as http://10.0.2.2:PORT):

  student     generate the student tree (make student); build version 5.0+1 of every
              package from it, assemble and check the repository as CI does
              (tools/pkg/k36publish.py), "upload" it to WEB/kern36/student/, build a release
              image (make release-image); boot it: pkg update, install a package; then change
              a user program (uname -o) and the kernel (uname -r) in the student tree, build
              5.0+2, publish it (only the changed packages are new), pkg update && pkg upgrade
              in the guest, reboot, see both changes; serve the old 5.0+1 repository again:
              refused (older serial); the student image does not trust the instructor key.
  lab         the lab-workflow disks (make fsimage) of 5.0+1: pkg upgrade leaves the held
              kernel alone with a one-line explanation, and refuses `pkg install kernel`.
  instructor  the full tree, signed with the instructor key, published under an unguessable
              path that needs HTTP Basic authentication: missing auth file, mode 0644, wrong
              password, a redirect to another host (10.0.2.100, QEMU guestfwd to the same
              server) gets no Authorization header, the right password works; the instructor
              image does not trust the student key.
Prints PASS/FAIL lines and a summary; exit status 1 on any failure."""
import os, re, secrets, shutil, socket, subprocess, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
TOP = os.path.abspath(os.path.join(HERE, '..', '..', '..'))
sys.path.insert(0, HERE)
import qemu_pkg as Q  # noqa: E402
from qemu_pkg import check, ok, bad  # noqa: E402,F401

PUBLISH = os.path.join(TOP, 'tools', 'pkg', 'k36publish.py')
EPOCH = '1795000000'          # SOURCE_DATE_EPOCH: reproducible builds, as in CI


def log(msg):
    print('updates_e2e: ' + msg, flush=True)


def sh(cmd, cwd=None, logf=None, env=None):
    e = dict(os.environ, SOURCE_DATE_EPOCH=EPOCH)
    e.update(env or {})
    r = subprocess.run(cmd, shell=True, cwd=cwd, capture_output=True, text=True, env=e)
    if logf:
        with open(logf, 'a') as f:
            f.write('$ %s\n%s%s\n' % (cmd, r.stdout, r.stderr))
    return r


def must(r, what):
    if r.returncode:
        print(r.stdout[-3000:], r.stderr[-3000:])
        raise SystemExit('updates_e2e: %s failed' % what)
    return r


def free_port():
    s = socket.socket()
    s.bind(('127.0.0.1', 0))
    p = s.getsockname()[1]
    s.close()
    return p


def publish(W, new, webdir, out, key, logf):
    """CI's publication: assemble (reusing unchanged published packages), then 'upload'."""
    shutil.rmtree(out, ignore_errors=True)
    must(sh('python3 -I %s assemble --new %s --prev %s --out %s --key %s --repo-tool %s/pkghost/k36pkg-repo'
            % (PUBLISH, new, webdir, out, key, os.path.dirname(new)), logf=logf), 'assemble')
    os.makedirs(webdir, exist_ok=True)
    for f in open(os.path.join(out, '.publish', 'upload.txt')).read().split():
        shutil.copy2(os.path.join(out, f), os.path.join(webdir, f + '.new'))
        os.replace(os.path.join(webdir, f + '.new'), os.path.join(webdir, f))
    for f in open(os.path.join(out, '.publish', 'delete.txt')).read().split():
        os.unlink(os.path.join(webdir, f))
    return open(os.path.join(out, '.publish', 'upload.txt')).read().split()


def fsck_gpt(img, O, what):
    p = lambda n, k: int(sh("sgdisk -i %d %s | awk '/%s sector/ {print $3}'" % (n, img, k)).stdout.strip())
    esp = img + '.esp'
    sh('dd if=%s of=%s bs=512 skip=%d count=%d 2>/dev/null' % (img, esp, p(1, 'First'), p(1, 'Last') - p(1, 'First') + 1))
    r = sh('fsck.fat -n %s' % esp)
    check(r.returncode == 0, '%s: fsck.fat -n on the EFI System Partition is clean' % what)
    os.unlink(esp)
    s2, e2 = p(2, 'First'), p(2, 'Last')
    r = sh('%s/host/fsck.k36fs %s@%d:%d' % (O, img, s2 * 512, (e2 - s2 + 1) // 8 * 4096))
    check(r.returncode == 0, '%s: fsck.k36fs on the root partition is clean' % what)


def esp_kernel(img, out):
    s1 = int(sh("sgdisk -i 1 %s | awk '/First sector/ {print $3}'" % img).stdout.strip())
    if os.path.exists(out):
        os.unlink(out)
    return sh('mcopy -i %s@@%d ::/kernel.elf %s' % (img, s1 * 512, out)).returncode == 0


def boot(work, disks, net, tag, user='root', pw='root'):
    g = Q.Guest(work, disks, net=net, tag=tag)
    if not g.login(user, pw):
        bad('%s: boot and log in' % tag)
        g.kill()
        return None
    time.sleep(4)               # DHCP
    return g


def reboot_wait(g):
    g.send('reboot\n')
    try:
        g.qemu.wait(120)
    except subprocess.TimeoutExpired:
        g.kill()


def main():
    args = sys.argv[1:]
    if not args or args[0].startswith('-'):
        print(__doc__)
        return 2
    W = os.path.abspath(args.pop(0))
    keys, only = None, None
    while args:
        a = args.pop(0)
        if a == '--keys': keys = os.path.abspath(args.pop(0))
        elif a == '--only': only = args.pop(0).split(',')
        else: print(__doc__); return 2
    want = lambda t: only is None or t in only
    skey, ikey = os.path.join(keys, 'kern36-student.sec'), os.path.join(keys, 'kern36-instructor.sec')
    os.makedirs(W, exist_ok=True)
    logf = os.path.join(W, 'build.log')
    port = free_port()
    BASE = 'http://10.0.2.2:%d' % port
    token = 'i-' + secrets.token_hex(16)
    SURL, IURL = BASE + '/kern36/student', BASE + '/kern36/' + token
    web = os.path.join(W, 'web')
    shutil.rmtree(web, ignore_errors=True)
    os.makedirs(web)
    authlog = os.path.join(W, 'authlog')
    srv = subprocess.Popen([sys.executable, '-I', os.path.join(HERE, 'httpd.py'), web, os.path.join(W, 'port')],
                           env=dict(os.environ, PORT=str(port), AUTH='teacher:c0rrect-horse', AUTH_PREFIX='/kern36/i-',
                                    AUTHLOG=authlog, OTHER_BASE='http://10.0.2.100:%d' % port))
    qwork = os.path.join(W, 'qemu')
    os.makedirs(qwork, exist_ok=True)
    netplain = 'user,id=n0'
    netother = 'user,id=n0,guestfwd=tcp:10.0.2.100:%d-cmd:socat - TCP:127.0.0.1:%d' % (port, port)
    try:
        IB = os.path.join(W, 'ib')                       # instructor build
        ivars = 'O=%s PKG_KEY=%s K36_INSTRUCTOR_URL=%s' % (IB, ikey, IURL)
        log('building the instructor tree (%s)' % IB)
        must(sh('make -j2 %s all' % ivars, cwd=TOP, logf=logf), 'instructor build')
        # ---------------------------------------------------------------- student
        ST = os.path.join(W, 'st', 'kern36')
        SB = os.path.join(W, 'sb')
        svars = 'O=%s PKG_KEY=%s K36_STUDENT_URL=%s' % (SB, skey, SURL)
        swebdir = os.path.join(web, 'kern36', 'student')
        if want('student') or want('lab'):
            log('generating the student tree')
            must(sh('make student O=%s STUDENT_DIR=%s' % (IB, ST), cwd=TOP, logf=logf), 'make student')
            real = re.search(r'K36_INSTRUCTOR_URL \?= \S*/(\S+)', open(os.path.join(TOP, 'tools/pkg/instructor.mk')).read()).group(1)
            r = sh('grep -rl -e %s -e "$(cut -d" " -f2 rootfs/etc/pkg/keys/kern36-instructor.pub)" %s' % (real, ST), cwd=TOP)
            check(r.stdout.strip() == '', 'student tree: no instructor key and no instructor repository path in any file')
            check(sorted(os.listdir(os.path.join(ST, 'rootfs/etc/pkg/keys'))) == ['README', 'kern36-student.pub'],
                  'student tree: rootfs/etc/pkg/keys has only the student key')
            log('student tree: version 5.0+1')
            must(sh('make -j2 %s all' % svars, cwd=ST, logf=logf), 'student build')
            must(sh('make %s packages PKG_VERSION=5.0+1' % svars, cwd=ST, logf=logf), 'student packages')
            up1 = publish(W, os.path.join(SB, 'repo'), swebdir, os.path.join(W, 'out-s1'), skey, logf)
            check(len(up1) > 20, 'student 5.0+1: first publication uploads every package (%d files)' % len(up1))
            r = sh('python3 -I %s check-student --repo %s/out-s1 --build %s/repo --kernel %s/kernel.elf '
                   '--other-kernel %s/kernel.elf --forbid %s --forbid "$(cut -d" " -f2 rootfs/etc/pkg/keys/kern36-instructor.pub)"'
                   % (PUBLISH, W, SB, SB, IB, token), cwd=TOP)
            check(r.returncode == 0, 'student 5.0+1: CI check: repository = student-tree build, student kernel, no instructor key/URL')
            if r.returncode: print(r.stderr)
            shutil.rmtree(os.path.join(W, 'pub-s1'), ignore_errors=True)
            shutil.copytree(swebdir, os.path.join(W, 'pub-s1'))
            must(sh('make %s release-image PKG_VERSION=5.0+1 PKG_DB_REPO=%s/out-s1' % (svars, W), cwd=ST, logf=logf), 'release image')
            simg = os.path.join(W, 's-release.img')
            shutil.move(os.path.join(SB, 'kern36-student-release.img'), simg)
            must(sh('make %s fsimage PKG_VERSION=5.0+1' % svars, cwd=ST, logf=logf), 'student lab image')
            for f in ('disk.img', 'k36fs.img'):
                shutil.copy(os.path.join(SB, f), os.path.join(W, 's-lab-' + f))
            esp_kernel(simg, os.path.join(W, 'k1.elf'))
            check(sh('cmp %s/k1.elf %s/kernel.elf' % (W, SB)).returncode == 0, 'student release image boots the student-tree kernel')

        if want('student'):
            g = boot(qwork, [simg], netplain, 'student-1')
            if g:
                rc, out = g.run('pkg sources')
                check(SURL in out and 'key=kern36-student' in out, 'student image: the source is the student repository, pinned to its key')
                rc, out = g.run('ls /etc/pkg/keys')
                check('kern36-student.pub' in out and 'kern36-instructor' not in out and 'kern36.pub' not in out,
                      'student release image: trusts only kern36-student.pub')
                rc, out = g.run('test -e /etc/pkg/hold')
                check(rc == 1, 'student release image: nothing held (no /etc/pkg/hold)')
                rc, out = g.run('pkg update', timeout=600)
                check(rc == 0 and 'signature OK' in out, 'student 5.0+1: pkg update over HTTP')
                rc, out = g.run('pkg remove -y editors && pkg install -y editors', timeout=600)
                check(rc == 0 and 'editors 5.0+1' in out, 'student 5.0+1: pkg install editors from the published repository')
                rc, out = g.run('pkg verify | tail -1')
                check('0 problems' in out, 'student 5.0+1: pkg verify clean')
                rc, out = g.run('uname -ro')
                check('0.3 kern36' in out, 'student 5.0+1: uname -ro says "0.3 kern36"')
                g.poweroff()
            fsck_gpt(simg, SB, 'student after 5.0+1')

            log('student tree: version 5.0+2 (uname -o and the kernel release changed)')
            p = os.path.join(ST, 'kernel/syscall/sys_misc.c')
            s = open(p).read()
            open(p, 'w').write(s.replace('strlcpy(u.release, "0.3", 65);', 'strlcpy(u.release, "0.3-upd2", 65);'))
            p = os.path.join(ST, 'user/bin/uname.c')
            s = open(p).read()
            open(p, 'w').write(s.replace('const char *os = strcmp(u.sysname, "Linux") ? u.sysname : "GNU/Linux";',
                                         'const char *os = "UPDATED-OS";'))
            must(sh('make -j2 %s all' % svars, cwd=ST, logf=logf), 'student build 2')
            must(sh('make %s packages PKG_VERSION=5.0+2' % svars, cwd=ST, logf=logf), 'student packages 2')
            up2 = publish(W, os.path.join(SB, 'repo'), swebdir, os.path.join(W, 'out-s2'), skey, logf)
            names = sorted(f.split('_')[0] for f in up2 if f.endswith('.k36pkg'))
            check('kernel' in names and 'coreutils' in names and 'editors' not in names and len(names) < 6,
                  'student 5.0+2: only the changed packages are new: %s' % ' '.join(names))
            r = sh('python3 -I %s check-student --repo %s/out-s2 --build %s/repo --kernel %s/kernel.elf --other-kernel %s/kernel.elf --forbid %s'
                   % (PUBLISH, W, SB, SB, IB, token), cwd=TOP)
            check(r.returncode == 0, 'student 5.0+2: CI check passes (reused packages identical to the new build)')
            if r.returncode: print(r.stderr)

            g = boot(qwork, [simg], netplain, 'student-2')
            if g:
                rc, out = g.run('pkg update && pkg upgrade -y', timeout=1800)
                check(rc == 0, 'student 5.0+2: pkg update && pkg upgrade -y')
                check(re.search(r'kernel 5\.0\+1 -> 5\.0\+2', out) is not None and re.search(r'coreutils 5\.0\+1 -> 5\.0\+2', out) is not None,
                      'student 5.0+2: kernel and coreutils upgraded')
                check('editors 5.0+1 ->' not in out, 'student 5.0+2: unchanged packages are not downloaded again')
                check('reboot to start the new kernel' in out, 'student 5.0+2: kernel postinst ran')
                rc, out = g.run('uname -o; ls /boot')
                check('UPDATED-OS' in out, 'student 5.0+2: the new uname runs at once (uname -o: UPDATED-OS)')
                check('kernel.old' in out, 'student 5.0+2: /boot/kernel.old kept')
                reboot_wait(g)
            fsck_gpt(simg, SB, 'student after the upgrade')
            esp_kernel(simg, os.path.join(W, 'k2.elf'))
            check(sh('cmp %s/k2.elf %s/kernel.elf' % (W, SB)).returncode == 0, 'student 5.0+2: /boot/kernel.elf is the new kernel (host check)')
            g = boot(qwork, [simg], netplain, 'student-3')
            if g:
                rc, out = g.run('uname -ro')
                check('0.3-upd2 UPDATED-OS' in out, 'student 5.0+2: after the reboot: new kernel and new program (uname -ro)')
                rc, out = g.run('pkg verify | tail -1')
                check('0 problems' in out, 'student 5.0+2: pkg verify clean after the reboot')
                rc, out = g.run('pkg list --upgradable')
                check(rc == 0 and '[installed' not in out, 'student 5.0+2: nothing left to upgrade')
                # rollback: the old repository (an older serial, correctly signed) served again
                shutil.rmtree(swebdir)
                shutil.copytree(os.path.join(W, 'pub-s1'), swebdir)
                rc, out = g.run('pkg update', timeout=600)
                check(rc != 0 and 'refusing an older index' in out, 'student: the older 5.0+1 repository served again is refused')
                rc, out = g.run('pkg list --installed | grep ^kernel')
                check('5.0+2' in out, 'student: ... and the system stays at 5.0+2')
                shutil.rmtree(swebdir)
                shutil.copytree(os.path.join(W, 'out-s2'), swebdir, ignore=shutil.ignore_patterns('.publish'))
                g.poweroff()
            fsck_gpt(simg, SB, 'student at the end')

        if want('lab'):
            # the lab-workflow disks of 5.0+1 (make fsimage), against the 5.0+2 repository
            if not want('student'):
                log('lab: publishing a 5.0+2 with a changed kernel')
                p = os.path.join(ST, 'kernel/syscall/sys_misc.c')
                s = open(p).read()
                open(p, 'w').write(s.replace('strlcpy(u.release, "0.3", 65);', 'strlcpy(u.release, "0.3-upd2", 65);'))
                must(sh('make -j2 %s all' % svars, cwd=ST, logf=logf), 'student build 2')
                must(sh('make %s packages PKG_VERSION=5.0+2' % svars, cwd=ST, logf=logf), 'student packages 2')
                publish(W, os.path.join(SB, 'repo'), swebdir, os.path.join(W, 'out-s2'), skey, logf)
            lw = os.path.join(W, 'lab')
            os.makedirs(lw, exist_ok=True)
            for f in ('disk.img', 'k36fs.img'):
                shutil.copy(os.path.join(W, 's-lab-' + f), os.path.join(lw, f))
            g = boot(qwork, [lw + '/disk.img', lw + '/k36fs.img'], netplain, 'lab')
            if g:
                rc, out = g.run('cat /etc/pkg/hold | grep -v "^#"')
                check(all(re.search(r'^%s ' % n, out, re.M) for n in ('kernel', 'bootloader', 'lab-tools')),
                      'lab image: /etc/pkg/hold holds kernel, bootloader and lab-tools')
                rc, out = g.run('pkg update && pkg upgrade -y', timeout=1800)
                check(rc == 0, 'lab image: pkg update && pkg upgrade -y succeeds')
                m = re.search(r'^pkg: not changing (.*)$', out, re.M)
                check(m is not None and 'kernel 5.0+1 (5.0+2 available)' in m.group(1) and 'make run' in m.group(1),
                      'lab image: one line explains that the kernel is held: "%s"' % (m.group(0)[:150] if m else '-'))
                check(re.search(r'kernel 5\.0\+1 ->', out) is None, 'lab image: the kernel is not upgraded')
                rc, out = g.run('pkg list --installed | grep -e ^kernel -e ^coreutils; ls /boot')
                check(re.search(r'^kernel\s+5\.0\+1 .*held', out, re.M) is not None and 'kernel.old' not in out,
                      'lab image: kernel 5.0+1 (held), /boot untouched')
                rc, out = g.run('pkg install -y kernel=5.0+2')
                check(rc != 0 and 'kernel is held' in out and 'not changing kernel' in out,
                      'lab image: pkg install kernel=5.0+2 refused with the explanation')
                g.poweroff()

        # ---------------------------------------------------------------- instructor
        if want('instructor'):
            log('instructor tree: version 5.0+1')
            iwebdir = os.path.join(web, 'kern36', token)
            must(sh('make %s packages PKG_VERSION=5.0+1' % ivars, cwd=TOP, logf=logf), 'instructor packages')
            publish(W, os.path.join(IB, 'repo'), iwebdir, os.path.join(W, 'out-i1'), ikey, logf)
            must(sh('make %s release-image PKG_VERSION=5.0+1 PKG_DB_REPO=%s/out-i1' % (ivars, W), cwd=TOP, logf=logf), 'instructor image')
            iimg = os.path.join(W, 'i-release.img')
            shutil.move(os.path.join(IB, 'kern36-instructor-release.img'), iimg)
            r = sh('curl -s -o /dev/null -w "%%{http_code}" http://127.0.0.1:%d/kern36/%s/INDEX' % (port, token))
            check(r.stdout == '401', 'instructor repository: the test server wants a password (HTTP %s)' % r.stdout)
            g = boot(qwork, [iimg], netother, 'instructor')
            if g:
                rc, out = g.run('pkg sources; ls /etc/pkg/keys')
                check(IURL in out and 'auth=instructor.auth' in out and 'key=kern36-instructor' in out,
                      'instructor image: the instructor repository with auth=instructor.auth')
                check('kern36-instructor.pub' in out and 'kern36-student' not in out, 'instructor image: trusts only the instructor key')
                rc, out = g.run('pkg update', timeout=600)
                check(rc != 0 and 'instructor.auth does not exist' in out, 'instructor: missing auth file: refused with a hint')
                g.run('mkdir -p -m 700 /etc/pkg/auth; echo teacher:c0rrect-horse > /etc/pkg/auth/instructor.auth; '
                      'chmod 644 /etc/pkg/auth/instructor.auth')
                open(authlog, 'w').close()
                rc, out = g.run('pkg update', timeout=600)
                check(rc != 0 and 'mode 0644' in out, 'instructor: auth file with mode 0644 refused')
                check(os.path.getsize(authlog) == 0, 'instructor: ... and no request was sent')
                g.run('echo teacher:wrong > /etc/pkg/auth/instructor.auth; chmod 600 /etc/pkg/auth/instructor.auth')
                rc, out = g.run('pkg update', timeout=600)
                check(rc != 0 and 'was not accepted' in out, 'instructor: wrong password: 401, not accepted')
                g.run('echo teacher:c0rrect-horse > /etc/pkg/auth/instructor.auth')
                rc, out = g.run('ls -l /etc/pkg/auth/instructor.auth')
                check('-rw-------' in out, 'instructor: the auth file is 0600 after rewriting it')
                open(authlog, 'w').close()
                rc, out = g.run('pkg update', timeout=600)
                check(rc == 0 and 'signature OK' in out, 'instructor: right password: pkg update')
                rc, out = g.run('pkg remove -y editors && pkg install -y editors', timeout=600)
                check(rc == 0 and 'editors 5.0+1' in out, 'instructor: pkg install over HTTP with Basic authentication')
                lines = open(authlog).read().split('\n')
                check(lines and all(' auth ' in l for l in lines if l), 'instructor: every request carried the credentials')
                g.run('mkdir -p /etc/pkg/sources.list.d; echo "repo %s/to-other/kern36/%s [key=kern36-instructor auth=instructor.auth]" > /etc/pkg/sources.list.d/o.list'
                      % (BASE, token))
                open(authlog, 'w').close()
                rc, out = g.run('pkg update', timeout=600)
                al = open(authlog).read()
                check(rc != 0 and 'not sent to a host other' in out, 'instructor: redirect to another host: the update fails, explained')
                check(re.search(r'^10\.0\.2\.2:%d auth /to-other/' % port, al, re.M) is not None and
                      re.search(r'^10\.0\.2\.100:%d none /kern36/' % port, al, re.M) is not None and
                      re.search(r'^10\.0\.2\.100:\d+ auth', al, re.M) is None,
                      'instructor: no Authorization header went to the other host (10.0.2.100)')
                g.run('echo "repo %s" > /etc/pkg/sources.list.d/o.list' % SURL)
                rc, out = g.run('pkg update', timeout=600)
                if want('student'):
                    check(rc != 0 and 'not a trusted key' in out, 'instructor image: an index signed with the student key is refused')
                g.run('rm /etc/pkg/sources.list.d/o.list')
                rc, out = g.run('pkg verify | tail -1')
                check('0 problems' in out, 'instructor: pkg verify clean')
                g.poweroff()
            fsck_gpt(iimg, IB, 'instructor')
            if want('student'):
                # the student image does not trust the instructor repository's key
                g = boot(qwork, [simg], netplain, 'student-4')
                if g:
                    g.run('mkdir -p -m 700 /etc/pkg/auth; echo teacher:c0rrect-horse > /etc/pkg/auth/t.auth; chmod 600 /etc/pkg/auth/t.auth; '
                          'mkdir -p /etc/pkg/sources.list.d; echo "repo %s [auth=t.auth]" > /etc/pkg/sources.list.d/i.list' % IURL)
                    rc, out = g.run('pkg update', timeout=600)
                    check(rc != 0 and 'not a trusted key' in out, 'student image: an index signed with the instructor key is refused')
                    g.run('rm /etc/pkg/sources.list.d/i.list')
                    g.poweroff()
    finally:
        srv.kill()
    print('updates_e2e: %d passed, %d failed' % (Q.P, Q.F))
    return 1 if Q.F else 0


if __name__ == '__main__':
    sys.exit(main())
