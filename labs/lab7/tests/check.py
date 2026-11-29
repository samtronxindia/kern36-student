#!/usr/bin/env python3
"""Lab 7 checker: recover each crashed image with YOUR k36fs-replay and compare the result
with the reference recovery, block for block, then run fsck.k36fs on it.

    python3 labs/lab7/tests/check.py --O /abs/build [NAME...]

Used by `make -C labs/lab7 test` and by the grader (labs/lab7/tests/tests.py). Images come
from k36fs-crashgen (labs/lab7/crashgen.c): NAME.img, NAME.expected, NAME.info."""
import argparse
import os
import shutil
import struct
import subprocess
import sys

BS = 4096
SCENARIOS = ['clean', 'one-txn', 'many-txns', 'no-commit', 'torn-commit', 'stale-body', 'bad-image',
             'stale-records', 'stale-revoke', 'revoke', 'revoke-reuse', 'wrap', 'jsb-torn', 'jsb-newest',
             'checkpointed', 'big-txn']


def blocks(path):
    with open(path, 'rb') as f:
        return f.read()


def blk(data, n):
    return data[n * BS:(n + 1) * BS]


def geometry(data):
    sb = blk(data, 0)
    # kfs_dsuper: block_count 0x28, journal_start 0x70, journal_blocks 0x78, ag_start 0x80
    count, = struct.unpack_from('<Q', sb, 0x28)
    jstart, = struct.unpack_from('<Q', sb, 0x70)
    jblocks, = struct.unpack_from('<I', sb, 0x78)
    agstart, = struct.unpack_from('<Q', sb, 0x80)
    return count, jstart, jstart + 2, jblocks - 2, agstart


def jsb_fields(b):
    magic, csum, blocknr = struct.unpack_from('<IIQ', b, 0)
    log_len, = struct.unpack_from('<I', b, 0x24)
    tail_seq, tail_pos, gen = struct.unpack_from('<QQQ', b, 0x30)
    return 'generation %d, tail_pos %d, tail_seq %d' % (gen, tail_pos, tail_seq) if magic == 0x534A464B else '(not a journal superblock)'


def parse_info(path):
    info = {'R': {}, 'S': {}, 'committed': [], 'stop': '', 'end': '', 'what': '', 'jsb': ''}
    for line in open(path):
        p = line.split()
        if not p:
            continue
        if p[0] == 'R':
            info['R'].setdefault(int(p[2]), []).append((int(p[1]), int(p[3])))
        elif p[0] == 'S':
            info['S'].setdefault(int(p[2]), []).append((int(p[1]), int(p[3])))
        elif p[0] == 'committed':
            info['committed'].append(int(p[2]))
        elif p[0] == 'stop':
            info['stop'] = line[5:].strip()
        elif p[0] == 'end':
            info['end'] = line.strip()
        elif p[0] == 'scenario':
            info['what'] = line.split(':', 1)[1].strip()
        elif p[0] == 'jsb':
            info['jsb'] = line.strip()
    return info


def explain(name, crash, exp, out, info):
    count, jstart, log_first, log_len, agstart = geometry(crash)
    n = min(len(exp), len(out)) // BS
    diff = [b for b in range(n) if blk(exp, b) != blk(out, b)]
    if not diff:
        return None
    b = diff[0]
    c, e, o = blk(crash, b), blk(exp, b), blk(out, b)
    tx = info['committed']
    txs = ('the reference accepts %d committed transaction(s)%s and stops at: %s' % (
        len(tx), (' (seq %d..%d)' % (tx[0], tx[-1])) if tx else '', info['stop'] or '?'))
    head = '%d block(s) differ from the reference recovery; the first is block %d: ' % (len(diff), b)
    if b in (jstart, jstart + 1):
        k = b - jstart
        if e == c and not tx:
            return head + ('journal superblock copy %d was changed, but the reference finds NO committed transaction in '
                           'this log, so recovery must not write anything. Either your scan accepted records the reference '
                           'rejects (every condition of lab7_check_record counts: magic, position, owner == seq, checksum), '
                           'or you write the journal superblock even when the scan finds nothing (return 0 then).\n  %s'
                           % (k, txs))
        if e == c:
            return head + ('journal superblock copy %d was changed, but with nothing to replay recovery must not write anything '
                           '(return 0 when the scan finds no committed transaction).' % k)
        if o == c:
            return head + ('journal superblock copy %d was not written. After replaying, mark the journal empty: '
                           'lab7_write_jsb(d, generation + 1, end_pos, end_seq + 1). Expected %s.\n  %s'
                           % (k, jsb_fields(e), txs))
        ts_e, ts_o = struct.unpack_from('<Q', e, 0x30)[0], struct.unpack_from('<Q', o, 0x30)[0]
        if jsb_fields(e) != jsb_fields(o) and ts_o > ts_e and '(not' not in jsb_fields(o):
            return head + ('journal superblock copy %d: your scan went further than the reference: it accepted a '
                           'transaction that the reference rejects (%s). Expected %s, yours has %s.\n  %s'
                           % (k, info['stop'] or '?', jsb_fields(e), jsb_fields(o), txs))
        return head + 'journal superblock copy %d: expected %s, yours has %s.\n  %s' % (k, jsb_fields(e), jsb_fields(o), txs)
    if log_first <= b < log_first + log_len:
        return head + 'it is inside the log (position %d): replay must only write target blocks that pass lab7_target_ok().' % (b - log_first)
    rs, ss = info['R'].get(b, []), info['S'].get(b, [])
    if o == c and e != c:
        seq, pos = rs[-1] if rs else (0, 0)
        if ss and any(rseq < seq for rseq, _ in ss):
            # the reference skipped an OLDER image of this block (revoked later) but wrote this newer one
            return head + ('it should hold the image of transaction %d (log position %d), which is NEWER than the revoke '
                           'of this block by transaction %d, but you skipped it. Skip an image only if its block was '
                           'revoked by a LATER transaction: lab7_revoked_by(target) > that image\'s own seq.'
                           % (seq, pos, max(rv for _, rv in ss)))
        return head + ('it should hold the image of transaction %d (log position %d), but you did not write it. '
                       'Did your scan stop too early, or skip a descriptor\'s images?\n  %s' % (seq, pos, txs))
    # a block written with the contents of a log block the reference never replays to it
    lpos = [p for p in range(log_len) if o != e and not ss and blk(crash, log_first + p) == o]
    if lpos and not any(p == lp for _, p in rs for lp in lpos):
        return head + ('you wrote the image at log position %d there, but the reference does not replay that image: '
                       'its transaction is NOT committed (missing/torn commit, bad image checksum, whole-transaction CRC '
                       'that does not match, wrong sequence number or position).\n  %s' % (lpos[0], txs))
    if e == c and o != c:
        if ss:
            return head + ('you replayed it, but the reference skips it: its image in transaction %d was REVOKED by the '
                           'later transaction %d (the block was freed and may now hold file data). Skip an image when '
                           'lab7_revoked_by(target) > its transaction\'s seq.' % (ss[-1][0], ss[-1][1]))
        return head + ('you replayed it, but the reference does not write it at all: its image is in a transaction that is '
                       'NOT committed (missing/torn commit, bad image checksum, whole-transaction CRC that does not '
                       'match, wrong sequence number or position).\n  %s' % txs)
    if len(rs) > 1:
        return head + ('this block is in %d committed transactions (seq %s); the LAST one must win: replay the transactions '
                       'in order, oldest first.' % (len(rs), ', '.join(str(s) for s, _ in rs)))
    return head + 'its contents differ from the image the reference wrote (transaction %s).\n  %s' % (
        rs[-1][0] if rs else '?', txs)


def check_one(O, name, images=None):
    """-> (ok, message)"""
    images = images or os.path.join(O, 'lab7', 'images')
    replay = os.path.join(O, 'lab7', 'k36fs-replay')
    fsck = os.path.join(O, 'host', 'fsck.k36fs')
    src = os.path.join(images, name + '.img')
    if not os.path.exists(replay):
        return False, 'k36fs-replay was not built (make -C labs/lab7 O=...)'
    if not os.path.exists(src):
        return False, 'image %s is missing (make -C labs/lab7 O=... images)' % src
    info = parse_info(os.path.join(images, name + '.info'))
    work = os.path.join(O, 'lab7', 'work')
    os.makedirs(work, exist_ok=True)
    out = os.path.join(work, name + '.img')
    shutil.copyfile(src, out)
    try:
        r = subprocess.run([replay, out], capture_output=True, text=True, timeout=60)
    except subprocess.TimeoutExpired:
        return False, 'k36fs-replay %s did not finish within 60 s (a loop that never ends? the log is circular: stop after log_len blocks)' % name
    scen = '  scenario: ' + info['what']
    if r.returncode < 0:
        return False, 'k36fs-replay crashed (signal %d) on %s.\n%s' % (-r.returncode, name, scen)
    if r.returncode != 0:
        return False, 'k36fs-replay failed on %s (exit %d): %s\n%s' % (name, r.returncode, (r.stderr or r.stdout).strip()[:300], scen)
    msg = explain(name, blocks(src), blocks(os.path.join(images, name + '.expected')), blocks(out), info)
    if msg:
        return False, msg + '\n' + scen + '\n  look at it with: k36fs-jdump ' + src
    f = subprocess.run([fsck, out], capture_output=True, text=True)
    if f.returncode != 0:
        return False, 'the recovered image matches the reference, but fsck.k36fs reports problems:\n' + f.stdout[-600:]
    return True, 'ok (%s)' % r.stdout.strip().split(': ', 2)[-1]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--O', required=True)
    ap.add_argument('--images')
    ap.add_argument('names', nargs='*')
    a = ap.parse_args()
    names = a.names or SCENARIOS
    bad = 0
    for n in names:
        ok, msg = check_one(os.path.abspath(a.O), n, a.images)
        print('%-4s %-14s %s' % ('PASS' if ok else 'FAIL', n, msg))
        bad += not ok
    print('%d of %d images recovered exactly like the reference' % (len(names) - bad, len(names)))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
