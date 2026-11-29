#!/usr/bin/env python3
"""grade.py - the kern36 lab autograder.

    make grade LAB=n [HIDDEN=1] [O=build]          (= grade.py --lab n --O build [--hidden])

    grade.py --lab n [--O DIR] [--hidden] [--json FILE] [--verbose]
        Build this tree in DIR, boot kern36 in QEMU (headless) as often as the lab's tests
        need, run them, print one line per test and "TOTAL: x/100   BONUS: y/z".
        Exit status 0 whenever grading itself worked (whatever the score), 1 otherwise.

    grade.py --submission n FILE... [--tree STUDENT_TREE] [--work DIR] [--hidden]
        Copy a clean student tree, drop the submitted FILEs into their places (matched by
        file name against the lab's SUBMIT list), grade it there.

    grade.py --batch n SUBMISSIONS_DIR [--tree STUDENT_TREE] [--work DIR] [--csv FILE] [--hidden]
        SUBMISSIONS_DIR has one sub-directory per student (its name is used as the student's
        name) holding that student's files (any depth). Grades each and writes a CSV for the
        gradebook: name, score, bonus, one column per test, failed tests.

The instructor tree's hidden tests (labs/labN/hidden/tests.py) are used with --hidden; with
--submission/--batch they are read from the INSTRUCTOR tree this script lives in, because a
student tree has none.
"""
import argparse
import csv
import io
import json
import os
import shutil
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import gradelib  # noqa: E402


def repo_root():
    return os.path.dirname(os.path.dirname(HERE))


def grade_tree(root, O, lab, hidden, verbose=False, quiet=False, hidden_from=None):
    log = (lambda m: None) if quiet else (lambda m: print(m, flush=True))
    lr = gradelib.LabRun(root, O, lab, hidden=hidden, log=log)
    if hidden_from:
        lr.hidden_from = hidden_from
    try:
        lr.grade()
    except gradelib.BuildError as e:
        print('grade: %s' % e, file=sys.stderr)
        return None, lr
    out = io.StringIO() if quiet else sys.stdout
    s = lr.report(out, verbose)
    return s, lr


def submit_files_for(root, lab):
    """The SUBMIT list of the lab's tests.py (without running the tests)."""
    path = os.path.join(root, 'labs', 'lab%d' % lab, 'tests', 'tests.py')
    ns = {}
    src = open(path).read()
    # only the SUBMIT assignment, evaluated safely enough for a list of strings
    import ast
    for node in ast.parse(src).body:
        if isinstance(node, ast.Assign) and any(getattr(t, 'id', '') == 'SUBMIT' for t in node.targets):
            ns['SUBMIT'] = ast.literal_eval(node.value)
    return ns.get('SUBMIT', [])


def default_student_tree():
    for cand in (os.environ.get('STUDENT_TREE'), os.path.join(repo_root(), 'build', 'student', 'kern36')):
        if cand and os.path.isfile(os.path.join(cand, 'Makefile')):
            return os.path.abspath(cand)
    return None


def prepare_base(tree, work):
    """A pristine build of the student tree, copied for every submission so that only the
    submitted files are recompiled."""
    base = os.path.join(work, 'base-build')
    stamp = os.path.join(base, '.base-ok')
    if not os.path.exists(stamp):
        print('grade: building the clean student tree once (%s) ...' % base, flush=True)
        r = subprocess.run(['make', '-s', '-j%d' % (os.cpu_count() or 2), 'O=' + base, 'kernel', 'loader',
                            'user', 'hosttools', 'labprogs', 'image', 'CMDLINE='],
                           cwd=tree, capture_output=True, text=True)
        if r.returncode != 0:
            raise SystemExit('grade: the clean student tree does not build:\n' + r.stdout[-2000:] + r.stderr[-2000:])
        open(stamp, 'w').close()
    return base


def place_files(tree_copy, files, wanted):
    """Copy each submitted file to the path in `wanted` with the same file name."""
    by_name = {}
    for w in wanted:
        by_name.setdefault(os.path.basename(w), []).append(w)
    placed, ignored = [], []
    for f in files:
        name = os.path.basename(f)
        if name in by_name:
            for dst in by_name[name]:
                shutil.copyfile(f, os.path.join(tree_copy, dst))
                os.utime(os.path.join(tree_copy, dst), None)
                placed.append(dst)
        else:
            ignored.append(f)
    return placed, ignored


def grade_one_submission(lab, files, tree, work, name, hidden, quiet=False):
    sub = os.path.join(work, 'sub', name)
    if os.path.exists(sub):
        shutil.rmtree(sub)
    os.makedirs(sub)
    tree_copy = os.path.join(sub, 'kern36')
    subprocess.run(['cp', '-a', tree, tree_copy], check=True)
    base = prepare_base(tree, work)
    O = os.path.join(sub, 'build')
    subprocess.run(['cp', '-a', base, O], check=True)
    wanted = submit_files_for(tree, lab)
    placed, ignored = place_files(tree_copy, files, wanted)
    if hidden:
        # the hidden tests exist only in the instructor tree: graft them into the copy
        src = os.path.join(repo_root(), 'labs', 'lab%d' % lab, 'hidden')
        if os.path.isdir(src):
            shutil.copytree(src, os.path.join(tree_copy, 'labs', 'lab%d' % lab, 'hidden'), dirs_exist_ok=True)
    if not quiet:
        print('grade: %s: placed %s%s' % (name, ', '.join(placed) or 'nothing',
                                          ('; ignored ' + ', '.join(os.path.basename(i) for i in ignored)) if ignored else ''))
    s, lr = grade_tree(tree_copy, O, lab, hidden, quiet=quiet)
    if s is not None:
        s['placed'], s['ignored'] = placed, [os.path.basename(i) for i in ignored]
    return s


def batch(lab, subdir, tree, work, csv_path, hidden):
    students = sorted(d for d in os.listdir(subdir) if os.path.isdir(os.path.join(subdir, d)))
    rows, tests = [], None
    t0 = time.time()
    for i, st in enumerate(students, 1):
        files = []
        for d, _, fs in os.walk(os.path.join(subdir, st)):
            files += [os.path.join(d, f) for f in fs]
        t1 = time.time()
        s = grade_one_submission(lab, files, tree, work, st, hidden, quiet=True)
        if s is None:
            rows.append({'name': st, 'score': 0, 'bonus': 0, 'tests': {}, 'failed': 'GRADER ERROR'})
            print('[%d/%d] %-24s grader error' % (i, len(students), st), flush=True)
            continue
        tests = tests or [(r['idx'], r['name'], r['max'], r['stretch']) for r in s['tests']]
        failed = '; '.join('%s%s' % (r['name'], ' (bonus)' if r['stretch'] else '') for r in s['tests'] if not r['passed'])
        if not s['placed']:
            failed = 'NO FILES MATCHED %s; ' % ' '.join(submit_files_for(tree, lab)) + failed
        rows.append({'name': st, 'score': s['total'], 'bonus': s['bonus'],
                     'tests': {r['idx']: (r['max'] if r['passed'] else 0) for r in s['tests']}, 'failed': failed})
        print('[%d/%d] %-24s %3d/100  bonus %d/%d  (%.0f s)' % (i, len(students), st, s['total'], s['bonus'],
                                                                s['bonus_max'], time.time() - t1), flush=True)
    with open(csv_path, 'w', newline='') as fh:
        w = csv.writer(fh)
        hdr = ['name', 'score', 'bonus'] + ['%d %s (%d%s)' % (i, n, m, ' bonus' if st else '') for i, n, m, st in (tests or [])] + ['failed tests']
        w.writerow(hdr)
        for r in rows:
            w.writerow([r['name'], r['score'], r['bonus']] + [r['tests'].get(i, 0) for i, _, _, _ in (tests or [])] + [r['failed']])
    print('grade: %d submissions in %.0f s -> %s' % (len(rows), time.time() - t0, csv_path))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--lab', type=int)
    ap.add_argument('--O', default='build', help='build directory (default: build)')
    ap.add_argument('--hidden', action='store_true')
    ap.add_argument('--json', help='also write the result as JSON to this file')
    ap.add_argument('--verbose', action='store_true')
    ap.add_argument('--submission', type=int, metavar='LAB')
    ap.add_argument('--batch', type=int, metavar='LAB')
    ap.add_argument('--tree', help='clean student tree (default: $STUDENT_TREE or build/student/kern36)')
    ap.add_argument('--work', help='scratch directory for --submission/--batch (default: /tmp/k36-grading)')
    ap.add_argument('--csv', default='grades.csv')
    ap.add_argument('args', nargs='*')
    a = ap.parse_args()

    if a.submission is not None or a.batch is not None:
        tree = os.path.abspath(a.tree) if a.tree else default_student_tree()
        if not tree:
            ap.error('no student tree: pass --tree or run `make student` first')
        work = os.path.abspath(a.work or '/tmp/k36-grading')
        os.makedirs(work, exist_ok=True)
        if a.batch is not None:
            if len(a.args) != 1:
                ap.error('--batch LAB SUBMISSIONS_DIR')
            batch(a.batch, os.path.abspath(a.args[0]), tree, work, a.csv, a.hidden)
            return 0
        if not a.args:
            ap.error('--submission LAB FILE...')
        s = grade_one_submission(a.submission, [os.path.abspath(f) for f in a.args], tree, work, 'submission', a.hidden)
        return 0 if s is not None else 1

    if a.lab is None:
        ap.error('--lab N is required')
    root = repo_root()
    s, lr = grade_tree(root, os.path.abspath(os.path.join(root, a.O) if not os.path.isabs(a.O) else a.O),
                       a.lab, a.hidden, a.verbose)
    if s is None:
        return 1
    if a.json:
        with open(a.json, 'w') as fh:
            json.dump(s, fh, indent=1)
    return 0


if __name__ == '__main__':
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        gradelib._kill_all()
        sys.exit(130)
