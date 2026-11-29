#!/usr/bin/env python3
"""k36publish.py - prepare a kern36 package repository for publication (docs/updates.md).

  k36publish.py assemble --new NEW --prev PREV --out OUT --key SECFILE [--keep N]
                         [--repo-tool K36PKG_REPO]
      NEW   a fresh `make packages` repository: every package at the new version
      PREV  what is published now (INDEX and *.k36pkg as downloaded; may be missing or empty)
      For each package of NEW: if the newest published version has the same CONTENT (control
      fields other than Version, every entry's type, mode, owner, path, link target and data,
      the maintainer scripts), the published file is kept and the new one is dropped, so
      clients download only what changed; otherwise the new file is used, and its version
      must be newer than every published version of that package. Up to N versions of every
      package are kept (default 3, the current one included): a client that read an older
      INDEX can still download what it lists. A file name that is already published with
      different bytes is refused (a published version is never rewritten).
      OUT receives the selected packages and the signed INDEX (`k36pkg-repo index`, which
      makes the serial larger than the published one: the published INDEX is copied to OUT
      first), and OUT/.publish/: upload.txt (files to upload, packages first, INDEX.sig and
      INDEX last), delete.txt (published packages to delete after the upload), summary.txt.

  k36publish.py check-student --repo OUT --build NEW --kernel KERNEL.ELF
                              [--other-kernel KERNEL.ELF] [--forbid STRING]...
      Before a STUDENT repository is uploaded: the newest version of every package in OUT has
      exactly the content of the student tree's build (NEW) of that package, and OUT has no
      package the student build lacks; the kernel package installs KERNEL.ELF (the student
      tree's kernel) and not --other-kernel (the instructor tree's, which contains every lab
      solution); no member of any package, no INDEX contains a --forbid string (the instructor
      repository's key and URL).

  k36publish.py digest FILE.k36pkg...       print the content digest (tests, debugging)
  k36publish.py vercmp A B                  print -1, 0 or 1 (the order of version.c)

Only the Python standard library; run with python3 -I.
"""
import argparse
import hashlib
import os
import re
import shutil
import struct
import subprocess
import sys

# ---- versions: the order of user/pkg/version.c (Debian's) ---------------------------------


def _order(c):
    if c == '~':
        return -1
    if c == '' or c.isdigit():
        return 0
    if c.isalpha():
        return ord(c)
    return ord(c) + 256


def _part_cmp(a, b):
    i = j = 0
    while i < len(a) or j < len(b):
        while (i < len(a) and not a[i].isdigit()) or (j < len(b) and not b[j].isdigit()):
            ca = _order(a[i] if i < len(a) and not a[i].isdigit() else '')
            cb = _order(b[j] if j < len(b) and not b[j].isdigit() else '')
            if ca != cb:
                return -1 if ca < cb else 1
            if i < len(a) and not a[i].isdigit():
                i += 1
            if j < len(b) and not b[j].isdigit():
                j += 1
        i2, j2 = i, j
        while i2 < len(a) and a[i2].isdigit():
            i2 += 1
        while j2 < len(b) and b[j2].isdigit():
            j2 += 1
        na, nb = int(a[i:i2] or '0'), int(b[j:j2] or '0')
        if na != nb:
            return -1 if na < nb else 1
        i, j = i2, j2
    return 0


def _split(v):
    epoch = 0
    if ':' in v:
        e, v = v.split(':', 1)
        epoch = int(e)
    if '-' in v:
        up, rev = v.rsplit('-', 1)
    else:
        up, rev = v, ''
    return epoch, up, rev


def vercmp(a, b):
    ea, ua, ra = _split(a)
    eb, ub, rb = _split(b)
    if ea != eb:
        return -1 if ea < eb else 1
    return _part_cmp(ua, ub) or _part_cmp(ra, rb)


# ---- the .k36pkg format (docs/packages.md section 2.1) -------------------------------------

class PkgError(Exception):
    pass


def read_pkg(path, want_data=False):
    """(control dict in order, entries, raw control text). Entries: dicts with type, mode,
    uid, gid, path, target, size, sha256 (hex) and, with want_data, data."""
    with open(path, 'rb') as f:
        blob = f.read()
    if len(blob) < 72 or blob[:8] != b'K36PKG\r\n':
        raise PkgError('%s: not a .k36pkg file' % path)
    ver, flags, clen, n, total = struct.unpack_from('<IIIIQ', blob, 8)
    if ver != 1 or flags != 0 or total != len(blob):
        raise PkgError('%s: unsupported or truncated package' % path)
    if hashlib.sha256(blob[:-40]).digest() != blob[-32:] or blob[-40:-32] != b'K36END\0\0':
        raise PkgError('%s: bad trailer (damaged file)' % path)
    ctext = blob[32:32 + clen].decode('utf-8')
    ctl = {}
    key = None
    for line in ctext.split('\n'):
        if not line:
            continue
        if line[0] in ' \t' and key:
            ctl[key] += '\n' + line
        else:
            key, _, val = line.partition(':')
            ctl[key] = val.strip()
    off = 32 + clen
    ents = []
    for _ in range(n):
        if blob[off:off + 4] != b'K36F':
            raise PkgError('%s: bad entry at %d' % (path, off))
        t = chr(blob[off + 4])
        plen, mode, uid, gid, tlen, size = struct.unpack_from('<HIIIIQ', blob, off + 6)
        sha = blob[off + 32:off + 64].hex()
        p = blob[off + 64:off + 64 + plen].decode('utf-8')
        tgt = blob[off + 64 + plen:off + 64 + plen + tlen].decode('utf-8')
        d0 = off + 64 + plen + tlen
        e = dict(type=t, mode=mode, uid=uid, gid=gid, path=p, target=tgt, size=size, sha256=sha)
        if want_data:
            e['data'] = blob[d0:d0 + size]
        ents.append(e)
        off = d0 + size
    return ctl, ents, ctext


def digest(path):
    """What a package installs, independent of its version and of the file's bytes."""
    ctl, ents, _ = read_pkg(path)
    h = hashlib.sha256()
    for k, v in ctl.items():
        if k.lower() != 'version':
            h.update(('%s: %s\n' % (k, v)).encode())
    for e in ents:
        h.update(('%(type)s %(mode)o %(uid)d %(gid)d %(size)d %(sha256)s %(path)s %(target)s\n' % e).encode())
    return h.hexdigest()


def pkg_name_version(path):
    ctl, _, _ = read_pkg(path)
    return ctl['Package'], ctl['Version']


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for b in iter(lambda: f.read(1 << 20), b''):
            h.update(b)
    return h.hexdigest()


def list_pkgs(d):
    """{name: [(version, filename), ...]} newest first, for every *.k36pkg in d."""
    out = {}
    if not os.path.isdir(d):
        return out
    for f in sorted(os.listdir(d)):
        if f.endswith('.k36pkg') and not f.startswith('.'):
            n, v = pkg_name_version(os.path.join(d, f))
            out.setdefault(n, []).append((v, f))
    import functools
    for n in out:
        out[n].sort(key=functools.cmp_to_key(lambda a, b: vercmp(b[0], a[0])))
    return out


def index_serial(path):
    try:
        m = re.search(r'^Serial: (\d+)$', open(path).read(), re.M)
        return int(m.group(1)) if m else 0
    except OSError:
        return 0


# ---- assemble ----------------------------------------------------------------------------------

def assemble(a):
    new, prev, out = a.new, a.prev, a.out
    if os.path.exists(out):
        shutil.rmtree(out)
    os.makedirs(os.path.join(out, '.publish'))
    newp, prevp = list_pkgs(new), list_pkgs(prev)
    if not newp:
        sys.exit('k36publish: %s: no packages' % new)
    upload, keep, notes = [], set(), []
    for name in sorted(newp):
        if len(newp[name]) != 1:
            sys.exit('k36publish: %s: %d versions of %s in a fresh build' % (new, len(newp[name]), name))
        nv, nf = newp[name][0]
        published = prevp.get(name, [])
        if published:
            pv, pf = published[0]
            if digest(os.path.join(prev, pf)) == digest(os.path.join(new, nf)):
                keep.add(pf)
                notes.append('%-16s %-14s unchanged (published)' % (name, pv))
                for v, f in published[1:a.keep]:
                    keep.add(f)
                continue
            if vercmp(nv, pv) <= 0:
                sys.exit('k36publish: %s %s changed but is not newer than the published %s: '
                         'publish from a newer commit (PKG_VERSION 5.0+N, N = commits on main)' % (name, nv, pv))
            if os.path.exists(os.path.join(prev, nf)) and sha256_file(os.path.join(prev, nf)) != sha256_file(os.path.join(new, nf)):
                sys.exit('k36publish: %s is already published with different content: refusing to rewrite it' % nf)
            for v, f in published[:a.keep - 1]:
                keep.add(f)
            notes.append('%-16s %-14s NEW (was %s)' % (name, nv, pv))
        else:
            notes.append('%-16s %-14s NEW' % (name, nv))
        shutil.copy2(os.path.join(new, nf), os.path.join(out, nf))
        upload.append(nf)
    # packages published but no longer built (removed from the manifest): keep the files for a
    # while (an old INDEX may list them), but the new INDEX does not offer them
    for name in sorted(set(prevp) - set(newp)):
        notes.append('%-16s dropped (no longer built; its files are deleted)' % name)
    for f in sorted(keep):
        shutil.copy2(os.path.join(prev, f), os.path.join(out, f))
    if os.path.isfile(os.path.join(prev, 'INDEX')):
        shutil.copy2(os.path.join(prev, 'INDEX'), os.path.join(out, 'INDEX'))
    r = subprocess.run([a.repo_tool, 'index', '-k', a.key, out], capture_output=True, text=True)
    if r.returncode:
        sys.exit('k36publish: k36pkg-repo index failed:\n' + r.stdout + r.stderr)
    old, now = index_serial(os.path.join(prev, 'INDEX')), index_serial(os.path.join(out, 'INDEX'))
    if now <= old:
        sys.exit('k36publish: the new serial %d is not larger than the published %d' % (now, old))
    published_files = set(f for v in prevp.values() for _, f in v)
    delete = sorted(published_files - keep - set(upload))
    with open(os.path.join(out, '.publish', 'upload.txt'), 'w') as f:
        f.write(''.join(x + '\n' for x in upload + ['INDEX.sig', 'INDEX']))
    with open(os.path.join(out, '.publish', 'delete.txt'), 'w') as f:
        f.write(''.join(x + '\n' for x in delete))
    summary = 'serial %d (published: %d); %d package files uploaded, %d kept, %d deleted\n' % (
        now, old, len(upload), len(keep), len(delete)) + ''.join('  ' + n + '\n' for n in notes)
    with open(os.path.join(out, '.publish', 'summary.txt'), 'w') as f:
        f.write(summary)
    print('k36publish: ' + summary, end='')


# ---- check-student -------------------------------------------------------------------------------

def check_student(a):
    problems = []
    outp, newp = list_pkgs(a.repo), list_pkgs(a.build)
    for name in sorted(set(outp) | set(newp)):
        if name not in newp:
            problems.append('%s: in the repository but not built by the student tree' % name)
            continue
        if name not in outp:
            problems.append('%s: built by the student tree but missing from the repository' % name)
            continue
        cur = os.path.join(a.repo, outp[name][0][1])
        if digest(cur) != digest(os.path.join(a.build, newp[name][0][1])):
            problems.append('%s: the repository\'s newest version (%s) differs from the student-tree build'
                            % (name, outp[name][0][0]))
    kfile = None
    if 'kernel' in outp:
        _, ents, _ = read_pkg(os.path.join(a.repo, outp['kernel'][0][1]))
        k = [e for e in ents if e['path'] == '/boot/kernel.elf']
        kfile = k[0]['sha256'] if k else None
    if kfile != sha256_file(a.kernel):
        problems.append('kernel: /boot/kernel.elf in the repository is not %s (the student-tree kernel)' % a.kernel)
    if a.other_kernel and kfile == sha256_file(a.other_kernel):
        problems.append('kernel: the repository holds the INSTRUCTOR kernel %s' % a.other_kernel)
    needles = [s.encode() for s in a.forbid if s]
    for name, vers in sorted(outp.items()):
        for v, f in vers:
            _, ents, ctext = read_pkg(os.path.join(a.repo, f), want_data=True)
            for e in ents:
                blob = e.get('data', b'') + e['target'].encode() + e['path'].encode()
                for s in needles:
                    if s in blob:
                        problems.append('%s: %s contains a forbidden string (%s...)' % (f, e['path'], s[:12].decode()))
            for s in needles:
                if s in ctext.encode():
                    problems.append('%s: control text contains a forbidden string' % f)
    for meta in ('INDEX', 'INDEX.sig'):
        p = os.path.join(a.repo, meta)
        if os.path.exists(p):
            data = open(p, 'rb').read()
            for s in needles:
                if s in data:
                    problems.append('%s contains a forbidden string' % meta)
    if problems:
        for p in problems:
            print('k36publish: STUDENT REPOSITORY CHECK FAILED: ' + p, file=sys.stderr)
        sys.exit(1)
    print('k36publish: student repository OK: %d packages, every one identical to the student-tree build; '
          'kernel = %s; no forbidden string' % (len(outp), os.path.basename(a.kernel)))


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='cmd', required=True)
    p = sub.add_parser('assemble')
    p.add_argument('--new', required=True)
    p.add_argument('--prev', required=True)
    p.add_argument('--out', required=True)
    p.add_argument('--key', required=True)
    p.add_argument('--keep', type=int, default=3)
    p.add_argument('--repo-tool', default='k36pkg-repo')
    p = sub.add_parser('check-student')
    p.add_argument('--repo', required=True)
    p.add_argument('--build', required=True)
    p.add_argument('--kernel', required=True)
    p.add_argument('--other-kernel')
    p.add_argument('--forbid', action='append', default=[])
    p = sub.add_parser('digest')
    p.add_argument('files', nargs='+')
    p = sub.add_parser('vercmp')
    p.add_argument('a')
    p.add_argument('b')
    a = ap.parse_args(argv)
    try:
        if a.cmd == 'assemble':
            if a.keep < 1:
                ap.error('--keep must be at least 1')
            assemble(a)
        elif a.cmd == 'check-student':
            check_student(a)
        elif a.cmd == 'digest':
            for f in a.files:
                print(digest(f), f)
        else:
            print(vercmp(a.a, a.b))
    except PkgError as e:
        sys.exit('k36publish: %s' % e)
    return 0


if __name__ == '__main__':
    sys.exit(main())
