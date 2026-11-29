#!/usr/bin/env python3
"""test_k36publish.py PKGHOST - tests of tools/pkg/k36publish.py (run by `make pkg-test`).
PKGHOST is the directory with k36pkg-build and k36pkg-repo ($(O)/pkghost)."""
import os, shutil, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
import k36publish as K  # noqa: E402

H = os.path.abspath(sys.argv[1])
P = F = 0


def check(cond, msg):
    global P, F
    if cond:
        P += 1
    else:
        F += 1
        print('FAIL: ' + msg)


def run(*cmd, ok=True):
    r = subprocess.run(cmd, capture_output=True, text=True)
    if ok and r.returncode:
        print(r.stdout, r.stderr)
        raise SystemExit('command failed: %s' % ' '.join(cmd))
    return r


def mkpkg(work, repo, name, version, content):
    tree = os.path.join(work, 'src-%s-%s' % (name, version))
    shutil.rmtree(tree, ignore_errors=True)
    os.makedirs(os.path.join(tree, 'usr/share', name))
    with open(os.path.join(tree, 'usr/share', name, 'file'), 'w') as f:
        f.write(content)
    ctl = os.path.join(work, 'ctl')
    with open(ctl, 'w') as f:
        f.write('Package: %s\nVersion: %s\nDescription: test %s\n' % (name, version, name))
    os.makedirs(repo, exist_ok=True)
    run(H + '/k36pkg-build', '-c', ctl, '-d', repo, tree)


def publish(work, new, prev, out, keep=3, ok=True):
    return run(sys.executable, '-I', os.path.join(os.path.dirname(HERE), 'k36publish.py'), 'assemble',
               '--new', new, '--prev', prev, '--out', out, '--key', os.path.join(work, 'k.sec'),
               '--keep', str(keep), '--repo-tool', H + '/k36pkg-repo', ok=ok)


def lines(p):
    return [l for l in open(p).read().split('\n') if l]


def main():
    # versions: the same order as version.c (tools/pkg/test_pkg.c)
    order = ["0.9", "1.0~rc1", "1.0~rc2", "1.0", "1.0-1", "1.0-1.1", "1.0-2", "1.0a", "1.0+fix", "1.0.1",
             "1.2", "1.10", "1.10.0~beta", "1.10.0", "2", "10", "1:0.1", "1:0.2", "2:0.0",
             ]
    for i, a in enumerate(order):
        for j, b in enumerate(order):
            check(K.vercmp(a, b) == (i > j) - (i < j), 'vercmp(%s, %s)' % (a, b))
    upd = ["5.0-1", "5.0+1", "5.0+9", "5.0+10", "5.0+100"]
    for a, b in zip(upd, upd[1:]):
        check(K.vercmp(a, b) < 0, 'vercmp %s < %s' % (a, b))
    check(K.vercmp('1.01', '1.1') == 0 and K.vercmp('1.0', '1.0-0') == 0, 'vercmp equalities')

    work = tempfile.mkdtemp(prefix='k36publish-')
    try:
        run(H + '/k36pkg-repo', 'keygen', work + '/k.sec', work + '/k.pub', 'test')
        # publication 1: everything new
        b1, b2, b3 = work + '/b1', work + '/b2', work + '/b3'
        for n in ('a', 'b', 'c'):
            mkpkg(work, b1, n, '5.0+1', n + ' one')
        publish(work, b1, work + '/none', work + '/p1')
        check(sorted(lines(work + '/p1/.publish/upload.txt')) ==
              sorted(['a_5.0+1_x86_64.k36pkg', 'b_5.0+1_x86_64.k36pkg', 'c_5.0+1_x86_64.k36pkg', 'INDEX.sig', 'INDEX']),
              'first publication uploads everything')
        check(lines(work + '/p1/.publish/upload.txt')[-2:] == ['INDEX.sig', 'INDEX'], 'INDEX last')
        check(run(H + '/k36pkg-repo', 'verify', '-p', work + '/k.pub', work + '/p1/INDEX', ok=False).returncode == 0,
              'INDEX signed')
        # publication 2: only b changed; c was rebuilt identically
        mkpkg(work, b2, 'a', '5.0+2', 'a one')
        mkpkg(work, b2, 'b', '5.0+2', 'b two')
        mkpkg(work, b2, 'c', '5.0+2', 'c one')
        publish(work, b2, work + '/p1', work + '/p2')
        check(lines(work + '/p2/.publish/upload.txt') == ['b_5.0+2_x86_64.k36pkg', 'INDEX.sig', 'INDEX'],
              'second publication uploads only the changed package')
        idx = open(work + '/p2/INDEX').read()
        check('Filename: a_5.0+1_x86_64.k36pkg' in idx and 'Filename: b_5.0+2_x86_64.k36pkg' in idx and
              'Filename: b_5.0+1_x86_64.k36pkg' in idx, 'INDEX: unchanged a stays 5.0+1, b at 5.0+2 and the old b kept')
        check(K.index_serial(work + '/p2/INDEX') > K.index_serial(work + '/p1/INDEX'), 'serial grows')
        check(lines(work + '/p2/.publish/delete.txt') == [], 'nothing deleted yet')
        # publication 3 with keep=2: b changes again; b 5.0+1 falls out
        mkpkg(work, b3, 'a', '5.0+3', 'a one')
        mkpkg(work, b3, 'b', '5.0+3', 'b three')
        mkpkg(work, b3, 'c', '5.0+3', 'c one')
        publish(work, b3, work + '/p2', work + '/p3', keep=2)
        check(lines(work + '/p3/.publish/delete.txt') == ['b_5.0+1_x86_64.k36pkg'], 'keep=2: the oldest b is deleted')
        check(os.path.exists(work + '/p3/b_5.0+2_x86_64.k36pkg') and os.path.exists(work + '/p3/b_5.0+3_x86_64.k36pkg'),
              'keep=2: two versions of b remain')
        # a changed package whose version is not newer is refused
        b4 = work + '/b4'
        mkpkg(work, b4, 'a', '5.0+3', 'a one')
        mkpkg(work, b4, 'b', '5.0+3', 'b four')
        mkpkg(work, b4, 'c', '5.0+3', 'c one')
        r = publish(work, b4, work + '/p3', work + '/p4', ok=False)
        check(r.returncode != 0 and 'not newer than the published' in r.stderr, 'changed but same version refused')
        # check-student: the repository equals the build; a foreign kernel is noticed
        kt = work + '/kern'
        for n, data in (('kernel', 'student kernel'), ):
            os.makedirs(kt + '/boot', exist_ok=True)
            with open(kt + '/boot/kernel.elf', 'w') as f:
                f.write(data)
        with open(work + '/ctl', 'w') as f:
            f.write('Package: kernel\nVersion: 5.0+3\nDescription: k\n')
        run(H + '/k36pkg-build', '-c', work + '/ctl', '-d', b3, kt)
        out3 = work + '/p3b'
        publish(work, b3, work + '/p2', out3)
        with open(work + '/ik.elf', 'w') as f:
            f.write('instructor kernel')
        cs = [sys.executable, '-I', os.path.join(os.path.dirname(HERE), 'k36publish.py'), 'check-student',
              '--repo', out3, '--build', b3, '--kernel', kt + '/boot/kernel.elf', '--other-kernel', work + '/ik.elf']
        r = run(*cs, ok=False)
        check(r.returncode == 0, 'check-student passes on a clean repository: ' + r.stderr)
        r = run(*(cs + ['--forbid', 'b three']), ok=False)
        check(r.returncode != 0 and 'forbidden string' in r.stderr, 'check-student finds a forbidden string')
        r = run(*(cs[:-4] + ['--kernel', work + '/ik.elf']), ok=False)
        check(r.returncode != 0 and 'not ' in r.stderr, 'check-student: wrong kernel noticed')
        mkpkg(work, out3, 'zz', '5.0+3', 'extra')
        r = run(*cs, ok=False)
        check(r.returncode != 0 and 'zz: in the repository but not built' in r.stderr, 'check-student: extra package noticed')
    finally:
        shutil.rmtree(work, ignore_errors=True)
    print('%s: k36publish tests: %d checks passed, %d failed' % ('FAIL' if F else 'PASS', P, F))
    return 1 if F else 0


if __name__ == '__main__':
    sys.exit(main())
