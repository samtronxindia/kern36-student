# Project 7 (optional): Journaling

ECE 3600 Operating Systems. Follows lecture L22, *Crash Consistency: FSCK and
Journaling* (OSTEP chapter 42). Host only: no kernel boot, everything runs on Linux. The
whole project is optional; it has no separate stretch part.

## Goals

- Read a real write-ahead journal on disk, record by record.
- Write the recovery that runs after a crash: find the committed transactions and redo
  them (OSTEP 42.3, "Recovery"), honouring revoke records.
- See why every check (commit block, checksums, sequence numbers) is there, by looking at
  crashed images that need it: for each check there is an image that only that check
  gets right.

## Background: the K36FS journal

K36FS (kern36's file system, `docs/k36fs.md` section 7) logs whole metadata blocks
(physical journaling, like ext3/ext4). An operation's changed blocks are first written to
the **log**, a circular area near the start of the volume, as one **transaction**:

```
| DESC | img | img | ... | DESC | img | ... | REVOKE | ... | COMMIT |
```
A **descriptor** lists the home locations (`tags[i].target`) and checksums of the images
that follow it. A **revoke** block lists blocks that this transaction freed. The
**commit** block is written last, after a disk flush: only with a valid commit block is
the transaction real. Later a **checkpoint** writes the blocks to their home locations and
moves the log's **tail** forward in the **journal superblock** (two copies, the newer
`generation` wins). Every log block carries a header with its own block number and the
transaction's sequence number (`owner`), and a checksum.

After a crash the log can hold committed transactions that never reached home, a last
transaction with a missing or torn commit, and records of older transactions that were
checkpointed long ago. Recovery replays exactly the committed ones, oldest first, and
then marks the journal empty.

**Revoke records** (OSTEP 42.3, "Tricky Case: Block Reuse"): block B is journalled as a
directory block in T1, the directory is deleted in T2 (B is revoked), and B is reused for
file data, which is not journalled. Replaying T1's image of B would overwrite the data. So
an image is skipped if a **later** transaction revoked its block.

## What you write: `labs/lab7/recover.c` (the only file you edit)

Five functions, each with the pseudo-code above its `TODO` (about 130 lines in total).
`labs/lab7/lab7.h` describes the helpers: block I/O, checksums (`lab7_block_csum`,
`lab7_image_csum`, `lab7_crc_add`), `lab7_log_next` (the log is circular),
`lab7_write_jsb`, and a revoke table.

1. `lab7_read_jsb`: choose the valid journal superblock copy with the highest generation.
2. `lab7_check_record`: is this log block a valid record of transaction `seq` at `pos`?
3. `lab7_scan`: from the tail, accept transactions while they are complete and consistent
   (every image checksum, commit length, first position and whole-transaction CRC); stop
   at the first one that is not.
4. `lab7_replay`: pass 1 collects the revokes, pass 2 writes the images in order, skipping
   those revoked later.
5. `lab7_recover`: steps 1-4, flush, write the next journal superblock (tail = where the
   scan stopped, the next sequence number after the scan, plus 1, which is the last committed sequence + 2), flush. With nothing to replay, write nothing.

The kernel and `fsck.k36fs` keep using the reference recovery (compiled into `prebuilt/`);
your code runs in the tool `k36fs-replay`.

## Build, look, test

```
make -C labs/lab7 O=$PWD/build              k36fs-replay, k36fs-jdump, k36fs-crashgen
make -C labs/lab7 O=$PWD/build images       crashed images in build/lab7/images/
build/lab7/k36fs-jdump build/lab7/images/wrap.img        the journal, record by record
cp build/lab7/images/one-txn.img /tmp/x.img
build/lab7/k36fs-replay -v /tmp/x.img       YOUR recovery, with your lab7_say() trace
make -C labs/lab7 O=$PWD/build test         all images, compared with the reference
```
`k36fs-jdump` shows both journal superblocks and every record from the tail with its own
checks; at the end it prints what the reference recovery decides for that image, which
you can compare with your `-v` trace. Each image `NAME.img` comes with `NAME.expected`
(the reference result) and `NAME.info` (the reference's transactions and every replay
decision). A test copies the image, runs your `k36fs-replay`, compares with the expected
image block for block, and runs `fsck.k36fs` on the result. A failure names the first
wrong block and why it is wrong ("it should hold the image of transaction 7", "it was
revoked by the later transaction 9", "it belongs to a transaction that is not committed").
From the repository root: `make grade PROJECT=7`.

| Image | What it needs | Points |
|---|---|---|
| clean | nothing to replay: change nothing | 5 |
| one-txn, many-txns | the whole algorithm; order matters (the same block in many transactions) | 10 + 10 |
| no-commit; torn-commit + stale-body | the last transaction has no (valid) commit block; or its commit's whole-transaction CRC does not match its body, although every record passes its own checks | 10; 5 |
| bad-image | an image does not match its descriptor checksum | 10 |
| stale-records + stale-revoke | records of an older transaction where the tail points (stale-revoke: a complete old transaction that only the owner == seq check rejects) | 5 |
| revoke, revoke-reuse | revoked blocks skipped, but newer images of them replayed | 10 + 5 |
| wrap | the live part of the log wraps around its end | 10 |
| jsb-torn, jsb-newest | choosing the journal superblock copy | 5 + 5 |
| checkpointed, big-txn | old records only; several descriptors per transaction | 5 + 5 |

**Submit** `labs/lab7/recover.c`.

## Hints and common mistakes

- Advance with `lab7_log_next(d, pos)`, never `pos + 1`.
- `nblocks` in the commit block counts the blocks BEFORE the commit block; `struct
  lab7_txn.nblocks` includes it.
- The whole-transaction CRC covers descriptors, images and revoke blocks, in log order.
  It is not redundant: after a recovery that finds nothing, the next transaction reuses
  the sequence number of the torn one and is written over its remnant (`stale-body`).
- Replay oldest first; skip an image only if it was revoked by a LATER transaction
  (`lab7_revoked_by(...) > t.seq`).
- Do not replay a target that fails `lab7_target_ok` (it would overwrite the log).
- With no committed transaction, return 0 without writing anything.
- There is no stretch part in this project (the whole project is optional).
