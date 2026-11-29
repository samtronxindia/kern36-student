#!/usr/bin/env python3
"""Host-only helper: split sh_cases.txt into tests/sh/NNN-name.sh and create the expected
outputs (.out) by running each case with a REFERENCE shell (default: bash, with "sh"
meaning bash and the host's coreutils on PATH). Expected files that were reviewed and
deliberately differ from bash are listed in OVERRIDES (kept as they are).
    python3 make_sh_tests.py [sh | util]"""
import os, subprocess, sys, tempfile, shutil

HERE = os.path.dirname(os.path.abspath(__file__))
KIND = sys.argv[1] if len(sys.argv) > 1 else 'sh'     # 'sh' or 'util'
OUT = os.path.join(HERE, '..', KIND)
cases = []
name, lines = None, []
for line in open(os.path.join(HERE, KIND + '_cases.txt')):
    if line.startswith('### '):
        if name: cases.append((name, ''.join(lines)))
        name, lines = line[4:].strip(), []
    else:
        lines.append(line)
if name: cases.append((name, ''.join(lines)))

os.makedirs(OUT, exist_ok=True)
refbin = tempfile.mkdtemp()
os.symlink(shutil.which('bash'), os.path.join(refbin, 'sh'))
env = dict(os.environ, PATH=refbin + ':/usr/bin:/bin', LC_ALL='C', HOME='/root')
overrides = set()
ov = os.path.join(HERE, KIND + '_overrides.txt')
if os.path.exists(ov):
    overrides = {l.strip() for l in open(ov) if l.strip() and not l.startswith('#')}
for i, (name, body) in enumerate(cases, 1):
    base = '%03d-%s' % (i, name)
    script = os.path.join(OUT, base + '.sh')
    with open(script, 'w') as f: f.write(body)
    if name in overrides and os.path.exists(os.path.join(OUT, base + '.out')): continue
    d = tempfile.mkdtemp()
    p = subprocess.run(['bash', script], cwd=d, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=30)
    with open(os.path.join(OUT, base + '.out'), 'wb') as f:
        f.write(p.stdout + ('[exit %d]\n' % p.returncode).encode())
    shutil.rmtree(d)
print('%d cases' % len(cases))
