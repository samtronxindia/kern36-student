# K36FS: format specification and design

K36FS is the kern36 filesystem: a journaling filesystem with its own on-disk format,
written from scratch for this teaching kernel. This document is the specification (every
on-disk byte is described here) and the design rationale. No code was copied from ext4, XFS
or any other implementation. Several well-known ideas were borrowed, and each is credited
where it is used (summary in section 12).

Source: `fs/k36fs/`. The library compiles both into the kernel (`-DKFS_KERNEL`) and into the
host tools. Its only link to the environment is `kfs_port.h`.

| File | Contents |
|---|---|
| `k36fs.h` | public API (frozen part plus a marked "Additions" section) |
| `kfs_disk.h` | on-disk structures with static asserts (this document, as C) |
| `kfs_internal.h` | internal interfaces (also used by fsck, the debug tool and the tests) |
| `kfs_port.h` | environment: allocation, mem/str functions, logging, panic |
| `crc32c.c` | software CRC32C, name hash |
| `cache.c` | metadata block cache, verification on read |
| `journal.c` | handles, transactions, commit, checkpoint |
| `journal_recover.c` | recovery at mount (Project 7; in the student tree it ships only as a prebuilt object) |
| `alloc.c` | allocation groups, block/inode bitmaps, the "pending free" rule |
| `inode.c` | inodes, extent B+tree |
| `dir.c` | extendible-hash directories |
| `file.c` | read/write/truncate (ordered data), orphan list, freeing inodes |
| `ops.c` | namespace operations, readdir, open-file holds |
| `super.c` | format, mount, unmount, sync, statfs |
| `check.c` | `kfs_fsck` (behind `fsck.k36fs`) |
| `tools/` | `mkfs.k36fs`, `fsck.k36fs`, `k36fs-debug`, Makefile |
| `tests/` | functional, crash-consistency, corruption and model-based tests |

## 1. Basics

* Block size: 4096 bytes. All block numbers and inode numbers are 64-bit.
* Byte order: little-endian. The structs in `kfs_disk.h` use natural alignment and explicit
  padding, and a static assert checks the size of each one. The code reads fields directly,
  so it assumes a little-endian CPU (`kfs_port.h` refuses to build otherwise). A big-endian
  port would wrap each field access in a conversion helper.
* Checksums: CRC32C (Castagnoli polynomial, reflected 0x82F63B78), computed in software with
  "slicing-by-4" tables. The register is never inverted at the end. Every checksum starts from
  the **volume seed** = CRC32C(~0, UUID).
* Times: nanoseconds since the Unix epoch, as 64-bit values.

### 1.1 The common metadata block header (32 bytes)

Every self-describing metadata block starts with this header:

```
off size field
0x00  4   magic     per block type ("KFSB", "KFAG", ...)
0x04  4   csum      CRC32C(seed, whole 4096-byte block with this field read as 0)
0x08  8   blocknr   the block's own location
0x10  8   owner     inode number / AG index / journal sequence; 0 if global
0x18  8   seq       sequence of the last transaction that wrote it (debug aid)
```

Because `blocknr` and `owner` are inside the checksummed area, a block written to the wrong
place, or a valid block from a different file, fails verification. The reader always knows
the location it read from and the owner it expected. The cache (`cache.c`) runs the full check
the first time a block is read from disk. Each later lookup checks the block type and owner
again, which is cheap. A corrupt pointer that names a block of the wrong kind is therefore
caught even when that block is already cached.

| Magic | Block |
|---|---|
| `KFSB` | superblock (primary and backup) |
| `KFAG` | allocation group header |
| `KFBB` / `KFIB` | block bitmap / inode bitmap |
| `KFEX` | extent tree node |
| `KFDH` / `KFDI` / `KFDL` | directory header / index / leaf |
| `KFSL` | long symlink target |
| `KFJS` / `KFJD` / `KFJR` / `KFJC` | journal superblock / descriptor / revoke / commit |

Inode table blocks are the exception: they hold 16 inodes with no header. Each inode
carries its own checksum, seeded with its inode number (section 4).

## 2. Volume layout

```
 block 0            1        2        3 ...... J      J+1 ......................... N-2   N-1
+--------------+--------+--------+------------------+--------+--------+-- - - --+------+--------+
| superblock   | jsb #0 | jsb #1 | journal log      |  AG 0  |  AG 1  |   ...   |unused| backup |
| (primary)    |        |        | (circular)       |        |        |         | tail |   SB   |
+--------------+--------+--------+------------------+--------+--------+-- - - --+------+--------+
                \______ journal: J blocks ________/

 one allocation group (AG), up to 32512 blocks:
+--------+--------------+--------------+-----------------------+-------------------------------+
| AG hdr | block bitmap | inode bitmap | inode table           | data blocks                   |
|  +0    |     +1       |     +2       | +3 .. +3+itable-1     |  (file data, extent nodes,    |
|        |              |              | (16 inodes per block) |   directory & symlink blocks) |
+--------+--------------+--------------+-----------------------+-------------------------------+
```

* The journal size `J` defaults to N/32, clamped to [256, 16384] blocks (1 to 64 MiB), and must
  be at least 256 blocks.
* Every AG has `ag_blocks` blocks (default and maximum 32512, which is all that one bitmap
  block can describe), except the last AG, which may be shorter. If the leftover tail is too
  small to hold an AG's metadata, it is left unused.
* Inode `n` lives in AG `n / inodes_per_ag`, at slot `n % inodes_per_ag`. Inode 0 is reserved
  and inode 1 is the root directory. The default density is one inode per 16 KiB.
* The minimum volume is 1024 blocks (4 MiB).

## 3. Superblock (block 0, backup in block N-1)

Only the first 512 bytes are used. The rest of the block is zero and is covered by the
checksum. The primary superblock is ordinary journalled metadata, because it holds the
orphan list head. The backup is rewritten at unmount and is read only when the primary fails
verification. Mount then rebuilds the primary from it.

```
0x000 32  header (magic KFSB, blocknr 0 or N-1, owner 0)
0x020  4  version (1)                0x024 4  block_size (4096)
0x028  8  block_count N
0x030  4  feat_compat                0x034 4  feat_ro_compat     0x038 4 feat_incompat
0x03C  4  state: 1 CLEAN, 2 MOUNTED
0x040 16  uuid                       0x050 32 label (NUL padded)
0x070  8  journal_start (1)          0x078 4  journal_blocks J (incl. both journal superblocks)
0x07C  4  ag_count                   0x080 8  ag_start (J+1)
0x088  4  ag_blocks                  0x08C 4  inodes_per_ag (multiple of 16, <= 32512)
0x090  4  last_ag_blocks             0x094 4  itable_blocks = inodes_per_ag / 16
0x098  8  inode_count = ag_count * inodes_per_ag
0x0A0  8  free_blocks                0x0A8 8  free_inodes    (exact only when state == CLEAN)
0x0B0  8  orphan_head                0x0B8 8  hash_seed (directory name hash)
0x0C0  8  mkfs_time_ns               0x0C8 8  mount_time_ns  0x0D0 8 write_time_ns
0x0D8  4  mount_count                0x0DC 4  reserved
0x0E0  8  backup_sb_block (N-1)      0x0E8 8  root_ino (1)
0x0F0 ... 0x1FF reserved (0)
```

Feature rules (the ext2 compat/ro_compat/incompat convention):
* A kernel that does not know an INCOMPAT bit refuses to mount.
* An unknown RO_COMPAT bit allows read-only mounts only.
* Unknown COMPAT bits are ignored.

Version 1 always sets INCOMPAT `JOURNAL|EXTENTS|HASHDIR|INLINE_SYM` and COMPAT `BACKUP_SB`.
RO_COMPAT `HUGE_DIR` is reserved for directories deeper than global depth 15.

`free_blocks` and `free_inodes` in the superblock are lazy summaries, like ext4's. They are
written when the superblock state is changed at mount and at unmount. The true counts live in
the AG headers and are summed at mount.

## 4. Allocation groups and inodes

### 4.1 AG header (`KFAG`, first block of the AG, owner = AG index)
```
0x00 32 header            0x20 4 ag_index          0x24 4 ag_blocks (this AG)
0x28  4 free_blocks       0x2C 4 free_inodes       0x30 4 used_dirs
0x34  4 itable_blocks     0x38 8 block_bitmap      0x40 8 inode_bitmap
0x48  8 inode_table       0x50 8 first_data        0x58..0x7F reserved
```

### 4.2 Bitmaps (`KFBB`, `KFIB`, owner = AG index)
Each bitmap block has the 32-byte header, then 4064 bytes = 32512 bits. In the block bitmap,
bit i means "block ag_base + i is in use". The AG's own metadata blocks and every bit past
the AG's end are always set. In the inode bitmap, bit i covers inode ag*ipg + i, and bits past
`inodes_per_ag` are set.

### 4.3 Inode (256 bytes, 16 per inode-table block)
```
0x00 2 mode (POSIX type bits + permissions)    0x02 2 iflags: 1 INLINE (symlink), 2 ORPHAN
0x04 4 nlink         0x08 4 uid       0x0C 4 gid
0x10 8 size (bytes)  0x18 8 blocks (4 KiB blocks: data + extent nodes)
0x20 8 atime_ns  0x28 8 mtime_ns  0x30 8 ctime_ns  0x38 8 crtime_ns
0x40 8 ino (its own number)    0x48 4 generation    0x4C 4 csum
0x50 8 orphan_next             0x58 8 parent (directories: "..")
0x60 8 version (change counter)                     0x68..0x7F reserved
0x80 128 data: extent tree root, or an inline symlink target (<= 128 bytes)
```
`csum = CRC32C(seed, ino as 8 bytes, the 256 bytes with csum read as 0)`. A slot of all zeros
has never been used. `mode == 0` means a free inode. A freed slot keeps its generation, and the
generation is incremented on reuse. Supported types: regular file, directory, symlink.
`.` and `..` are not stored as directory entries. `..` is the `parent` field, and `rename`
updates it.

Owner (milestone 4): `uid`/`gid` are set at creation from `kfs_set_creds` (default 0:0) and
changed by `kfs_chown`; `mode` keeps the 12 permission bits including set-user-ID (04000),
set-group-ID (02000) and sticky (01000). The library stores them; who may change what is the
VFS's business (docs/security.md).

Timestamps: crtime, mtime and ctime are maintained; `kfs_utimens` sets atime/mtime explicitly
(ctime = now). atime is set at creation and is never updated on read (like `noatime`), because updating it would turn every read into a journalled
write.

## 5. File mapping: the extent B+tree

```
extent node header (16 bytes): magic 0xE7E7 | count | max | depth | 8 reserved
leaf entry  (16): lblk u32 | len u32 (bit 31 reserved: "unwritten") | pblk u64
index entry (16): lblk u32 | reserved u32 | child u64

 inode.data[128] = header + 7 entries          tree block (KFEX, owner = ino) =
                                               32 hdr + 16 node hdr + 253 entries
           root (depth 2, in the inode)
          /            |             \
     [index]        [index]        [index]          depth 1 (blocks)
     /  |  \         /    \          ...
 [leaf][leaf]...  [leaf] [leaf]                     depth 0: extents (lblk, len, pblk)
```

* Every leaf is at the same depth. The maximum depth is 5, which is far more than needed: depth
  2 already maps 7*253*253 = 448,063 extents.
* Logical block numbers are 32-bit, so files can reach 2^32 blocks = 16 TiB. That exceeds the
  required 2^40 bytes.
* Holes are just missing extents, and they read as zeros. Sparse files are therefore free.
* Index key rule: entry i (i > 0) is less than or equal to every logical block in child i and
  greater than every logical block in child i-1. Entry 0's key is never relied on.
* **Insert** (only into holes): walk down to the leaf. If the new extent continues the left
  neighbour both logically and physically, the neighbour simply grows (the common append case).
  If the leaf is full, the lowest full node whose parent has room is split, or the root is
  pushed down one level, and the walk restarts. When the split is at the right edge (an
  append), only the last entry moves to the new node, so sequentially written files keep full
  nodes. The code is iterative and uses an explicit path array, with no recursion.
* **Trim** (truncate/delete) always removes the rightmost extent, frees blocks, frees empty
  nodes bottom-up, and resets the root to an empty leaf when it empties. Because only the right
  edge ever shrinks, no node merging is needed.
* New blocks are allocated with goal = (physical block of logical block - 1) + 1, so a growing
  file stays contiguous. A first block goes near the inode's AG.

## 6. Directories: extendible hashing

```
logical block 0 (KFDH)                    leaves 1..n (KFDL)
+---------------------------------+       +------------------------------------------+
| hdr | global depth G | nleaves  |       | hdr | local depth L | prefix | count |   |
| nentries | index[512] (G <= 9)  |       | used | entries (packed, 8-byte aligned)  |
+---------------------------------+       +------------------------------------------+
            | index[slot] = leaf number    entry: ino u64 | hash u64 | name_len u8 |
            v                                     ftype u8 | rec_len u16 | name
   slot = top G bits of hash(name)                (rec_len = (20 + name_len) rounded to 8)
 index blocks (KFDI) at logical 2^30 + k: 1016 slots each, used when G > 9
```

* The name hash is FNV-1a seeded with the volume's `hash_seed`, followed by the splitmix64
  finaliser, keeping 62 bits.
* **Lookup** reads the header (or one index block) and one leaf, whatever the directory size.
* **Insert**: if the leaf has room, append the entry. Otherwise, if L < G, split the leaf on hash
  bit L+1 into a new leaf at logical block n+1 and repoint the 2^(G-L-1) slots that now belong
  to it. If L == G, double the index first: new slot i takes old slot i/2, written from the top
  down so that no slot is overwritten before it is read. At G = 10 the index moves from the
  header into index blocks. The maximum G is 15 (32768 leaves, millions of entries). Leaves
  never merge, and a directory never shrinks.
* **readdir cookies** are positions in hash space, not on disk. Cookie 0 is `.`, cookie 1 is `..`,
  cookie 2 is "start of the entries", and after returning an entry with hash h the cookie is
  h + 3. The next call returns the smallest hash greater than h, scanning the leaf that covers
  h + 1 and then following leaves by prefix. Splits, inserts and deletes of other names
  therefore never make an iteration skip or repeat an entry. The cost is that two names whose
  62-bit hashes collide cannot coexist in one directory (`KFS_EEXIST`, probability about
  n²/2^63). This is the same trade-off as ext4's hash-ordered readdir cookies.
* Every directory block is journalled metadata. A new directory costs 2 blocks (header + one
  leaf). Directory size = (nleaves + 1) * 4096.
* `rename` refuses to move a directory into its own subtree by walking `parent` pointers up from
  the destination (iteratively, bounded by the inode count). A directory's nlink is 2 + the
  number of its subdirectories.

Symlinks of up to 128 bytes live in `inode.data` (flag INLINE). Longer ones, up to 4000 bytes,
use one journalled `KFSL` block mapped at logical block 0, with the target at offset 0x20.

## 7. The journal

### 7.1 On disk
```
jsb #0, jsb #1 (KFJS, 128 bytes used):
0x00 32 hdr | 0x20 4 version | 0x24 4 log_len | 0x28 8 log_first | 0x30 8 tail_seq
0x38 8 tail_pos | 0x40 8 generation | rest reserved

log (circular, positions 0..log_len-1, block = log_first + pos), one transaction:
+------+-----+-----+--   --+------+-----+--  --+--------+--------+--------+
| DESC | img | img |  ...  | DESC | img | ...  | REVOKE | ...    | COMMIT |
+------+-----+-----+--   --+------+-----+--  --+--------+--------+--------+
 \___ up to 253 images per descriptor ___/       502 block numbers each

DESC   (KFJD, owner = seq): count u32, then tags {target u64, csum u32, flags u32}
REVOKE (KFJR, owner = seq): count u32, then u64 block numbers
COMMIT (KFJC, owner = seq): nblocks u32 (blocks before the commit), txn_crc u32
       (CRC32C over all those blocks in log order), commit_time_ns, first_pos
image csum = CRC32C(seed, seq, target, image)
```
The journal superblock is rewritten in place at every checkpoint. Generation g goes to copy
`g & 1`, and mount uses the valid copy with the highest generation, so a torn write of one copy
cannot make the volume unmountable. The log needs no "escaping" of image blocks (JBD2 needs it):
images are never parsed, only located through their descriptor, and every record header must
match its position, sequence and checksum.

### 7.2 Handles and transactions
Every operation that changes metadata is a **handle**:
`kfs_tx_begin(credits)`, then `kfs_tx_dirty(buf)` before each block it modifies, then
`kfs_tx_end(err)`.
* `credits` is an upper bound on the blocks the handle will dirty: 192 for namespace operations,
  96 for one write/truncate chunk. Before the handle starts, the journal makes room by
  committing and, if needed, checkpointing. A running transaction is capped at
  `min(log_len/2, cache/4)` blocks.
* `kfs_tx_dirty` saves an **undo copy** of the block the first time a handle touches it. If the
  operation fails part-way (ENOSPC, corruption, I/O error), `kfs_tx_end(err)` restores every
  touched block, its list membership, the revoke list, the pending-free marks and the
  allocator hints. A transaction therefore only ever contains complete operations.
* Handles are batched into one running transaction. It commits after `commit_every` handles
  (default 32), when it would not fit the log, under cache pressure, on `kfs_sync` and at
  unmount.
* Long operations run as a series of handles: a write is chunked, and truncate and delete trim
  48 extents (or 48 metadata blocks) per handle. Each handle leaves a consistent filesystem, and
  the orphan list (7.6) finishes the work if a crash comes in between.

### 7.3 Commit protocol (`kfs_commit`)
1. Seal: recompute the checksums of every dirty block (header csum, or the inode csums of
   modified slots).
2. Write descriptor + image blocks, then revoke blocks, at the log head.
3. **FLUSH.** This makes the log body durable. It also makes durable the file data written
   earlier by `kfs_write` into newly allocated blocks (ordered mode).
4. Write the commit block (seq, nblocks, txn_crc).
5. **FLUSH.** The transaction is now durable. Its buffers move to the checkpoint list, and the
   blocks it freed become reusable (7.5).

### 7.4 Checkpoint (`kfs_checkpoint`, only with no running transaction)
1. Write every committed buffer to its home location.
2. **FLUSH.** The home copies are now durable.
3. tail = head, tail_seq = next_seq. Write the journal superblock (next generation, alternate
   copy).
4. **FLUSH.** Only after this may log space be reused.

### 7.5 Revoke records and the reuse rule
There are two hazards when a block changes owner:
* **Stale replay.** Metadata block B is logged in transaction T1, freed in T2, then reused as
  file *data*, which is not journalled. A crash before the checkpoint would replay T1's image of
  B over the new data. When a metadata block is freed, the transaction therefore records a
  **revoke** for B and drops any cached or pending write of it. During recovery an image is
  skipped if a *later* transaction revoked its block. Reuse as metadata in the same transaction
  needs no special case: the later copy wins. (Idea from JBD2.)
* **Premature reuse.** If B is freed by the running transaction and handed to another file
  before that transaction commits, a crash brings back the old owner pointing at the new
  owner's data. Blocks freed by the running transaction are therefore marked in a per-AG
  in-memory "pending" bitmap, which the allocator skips until the commit is durable. (ext4
  solves the same problem with "committed data" bitmaps.)

### 7.6 Orphan list
The superblock's `orphan_head` and each inode's `orphan_next` form a singly linked list. An
inode is put on it, in the same handle that makes it necessary, when:
* its last name is removed (nlink 0), and freeing its blocks will take further handles;
* a truncate needs more than one handle;
* it is unlinked while the VFS holds it open (`kfs_inode_hold`, see 9).

The last handle of the operation takes the inode off the list. Read-write mount walks the
list: inodes with nlink 0 are freed, the others are trimmed to their size. (Idea from ext3/4.)

### 7.7 Recovery (`kfs_journal_load`, at every mount)
1. Read both journal superblock copies and take the valid one with the highest generation.
   This gives `tail_pos` and `tail_seq`.
2. **Scan.** Starting at tail_pos and expecting sequence s = tail_seq, accept a transaction
   only if:
   * every record header has the right magic, its own log block number, owner == s and a valid
     checksum;
   * every image matches its descriptor checksum;
   * the commit block's nblocks and first_pos match;
   * the CRC over the whole transaction matches.

   Then s += 1 and the scan continues after the commit. It **stops at the first transaction
   that fails any check**, or when it has consumed log_len blocks.
3. **Revoke pass.** Collect (block → highest revoking sequence) from the accepted transactions.
4. **Replay pass.** In sequence order, write every image whose block was not revoked by a
   later transaction to its home location. A read-only mount puts the images in the cache as
   pinned, never-written buffers instead ("replay into memory").
5. Read-write only: FLUSH, set tail = end of scan and tail_seq = next_seq = last + 2, write the
   journal superblock, FLUSH. Skipping one sequence number means no future transaction can
   share a number with a torn remnant of the incomplete one.

Then mount loads the AG headers, checks the root, processes the orphan list and marks the
superblock MOUNTED (through the journal). Unmount commits, marks it CLEAN with exact free
counts, checkpoints, and refreshes the backup superblock.

### 7.8 Why every crash point is safe
"Durable" means written and followed by a completed FLUSH. A device may lose, reorder or tear
(at sector granularity) any write that was not followed by a flush.

| Crash during... | Disk afterwards | Recovery result |
|---|---|---|
| `kfs_write` before commit (data to new blocks) | data in blocks that are free on disk | old state; the data is unreachable |
| commit step 2 (log body) | a partial log body; the commit record cannot exist yet | scan stops at this transaction: old state |
| between step 3 and step 5 | log body + data durable; the commit block may be missing or torn | missing/torn commit fails its checksum: old state. Complete commit: new state. Data was durable before the commit, so the new state never points at unwritten blocks |
| after step 5 | transaction durable | replayed: new state |
| checkpoint step 1 | some home blocks new, some old or torn | tail not yet advanced, so replay rewrites all of them (idempotent) |
| checkpoint step 3 (jsb) | one jsb copy may be torn | the other copy is valid; its tail is older, but the log since then is intact (nothing was written after step 2's flush), so replay is idempotent |
| after step 4 | log space reused | tail is past it: never scanned |
| a later commit wraps over old log space | old records overwritten | they are before the durable tail |
| a freed metadata block reused for data | stale image still in the log | the revoke in the freeing transaction suppresses it |
| between the handles of a long truncate/delete | partly trimmed file on the orphan list | mount finishes the job; space is not leaked |

In-place overwrites of *already allocated* file blocks are not journalled. As with ext4
`data=ordered`, such an overwrite may be partly visible after a crash (each block or sector is
old or new). Metadata operations, and writes into new space, are atomic.

## 8. Metadata cache

* A hash table plus an LRU list of 4 KiB buffers (default 4096 buffers = 16 MiB, set with
  `kfs_mount_ex`).
* A buffer is pinned while referenced, dirty (running transaction), awaiting checkpoint,
  holding a read-only replay image, or holding an undo copy.
* Clean buffers are evicted LRU-first.
* Pinned buffers can temporarily push the cache over its limit. The next handle then sees
  cache pressure and commits + checkpoints, which unpins them. The bound on pinned buffers is
  the journal's transaction cap.
* File data bypasses the cache.

## 9. API notes

The frozen API is in `k36fs.h`. These are the additions, all listed in its "Additions"
section:

* `kfs_mount_ex(dev, flags, opts, out)`: cache size and commit interval.
* `kfs_format_ex(dev, opts, ext)`: AG size, which tests use to get many AGs on small volumes.
* `kfs_fsck(dev, flags, report, ctx)`: the checker. Returns 0, the number of problems, or < 0.
* `kfs_inode_hold / kfs_inode_release`: open-file support for the VFS. While an inode is held,
  removing its last name (unlink, rmdir, rename-over) does not free it. It stays usable with
  nlink 0 on the orphan list. The last release frees it. After a crash, mount frees it.
  `kfs_unmount` frees inodes that are still held and dead.
* `KFS_EPERM` (-1): `kfs_link` on a directory.
* Milestone 4: `kfs_set_creds(fs, uid, gid)` - the owner of inodes created by later
  `kfs_create`/`kfs_mkdir`/`kfs_symlink` on this mount (recorded in the same transaction
  as the inode); `kfs_chown(fs, ino, uid, gid)` (`KFS_ID_KEEP` = unchanged) and
  `kfs_utimens(fs, ino, atime_ns, mtime_ns)` (`KFS_TIME_KEEP` = unchanged): one journalled
  transaction each, ctime updated, EROFS on read-only mounts. `KFS_S_ISUID/ISGID/ISVTX`.
  No format change: the inode always had uid and gid fields.
* `mkfs.k36fs -d DIR` copies everything as root:root with the host permission bits, then
  applies an ownership map (`-o FILE`, or `DIR/.k36fs-owners`, which is not copied):
  lines `PATH UID GID [MODE]`, `PATH/...` for a subtree, paths not in the image skipped
  (`-v` lists them). The image's map is `rootfs/.k36fs-owners` (home directories, 0600
  `/etc/shadow`, 1777 `/tmp`, set-user-ID `sudo`/`su`/`passwd`).

The library is not thread-safe; callers serialise access (one CPU, and kernel code is not
preempted). A fatal
I/O error during commit or checkpoint puts the volume into a sticky error state, and every
later call returns `KFS_EIO`. `kfs_unmount` always frees the `kfs_fs`.

## 10. Limits

| Item | Limit |
|---|---|
| volume | 2^48 blocks (1 EiB) by format check; at least 4 MiB |
| file size | 2^44 bytes (16 TiB), 32-bit logical block numbers |
| name | 255 bytes, any byte except `/` and NUL |
| symlink target | 4000 bytes (128 inline) |
| links | 65000 |
| directory | 32768 leaves (global depth 15), about 2-4 million entries |
| inodes | `inode_count` fixed at format (one per 16 KiB by default) |
| journal | 256 .. 65536 blocks |

## 11. Not implemented, reserved, known weaknesses

* **Reserved in the format, not implemented:** unwritten (preallocated) extents (bit 31 of
  `len`); RO_COMPAT `HUGE_DIR`.
* **Directories never shrink and leaves never merge.** Deleting most of a big directory leaves
  its blocks allocated until rmdir.
* **Lazy superblock counters.** Free counts in the superblock are exact only after a clean
  unmount; fsck checks them only then.
* **Hash collisions.** Two names with the same 62-bit hash cannot coexist in one directory
  (`KFS_EEXIST`).
* **In-place data overwrites are not atomic** (ordered mode, as in ext4). There is no data
  journaling mode.
* **Media corruption inside the journal.** Recovery stops at the first bad transaction. If a
  *committed* transaction in the middle of the log is damaged by the media (not by a crash), any
  later transactions are dropped. If a checkpoint had already started writing those later
  transactions home, the volume can end up inconsistent, and fsck will say so. The same applies
  if the newest journal superblock copy is damaged while the older copy's log region has
  already been reused. A crash alone (lost, reordered or torn unflushed writes) never causes
  this: the crash tests cover it.
* **fsck false positive.** fsck counts a corrupt journal superblock copy as a problem only when
  the home superblock says CLEAN. A power cut during the very last journal-superblock write of
  `kfs_unmount` looks exactly like media damage; the next read-write mount repairs it either
  way.
* **Performance is not tuned.** Checkpoints write one block per call in list order, every
  checkpoint forces two flushes, and the allocator is first-fit from a goal.
* **No online repair.** fsck only reports.
* **Big-endian CPUs are unsupported** (see 1).

## 12. Comparison with ext4/JBD2 and XFS; credits

| | K36FS | ext4 + JBD2 | XFS |
|---|---|---|---|
| journal type | physical block images | physical block images | logical (item deltas), in-core log items |
| commit | desc+images, FLUSH, commit, FLUSH; per-image and whole-transaction CRC32C | same shape; CRC32C v3 tags; optional async commit | log records with CRCs, LSN ordering |
| freed metadata reuse | revoke records + pending-free bitmap | revoke records + committed-data bitmaps | busy extent list |
| data mode | ordered (data flushed before commit) | ordered by default (also writeback, journal) | metadata only, unwritten extents for safety |
| allocation | AGs, bitmaps, goal-based first fit | block groups, bitmaps, mballoc buddy | AGs, free-space B+trees by block and by size |
| file mapping | extent B+tree, 7 in the inode | extent tree, 4 in the inode | extent B+tree (bmbt) |
| directories | extendible hashing, hash cookies | htree (hashed B-tree), hash cookies | dir2 B+trees on hash |
| inodes | fixed table per AG, 256 B | fixed table per group, 256 B | dynamically allocated chunks |
| checksums | CRC32C on everything, seeded by UUID+location/owner | metadata_csum (similar) | CRC32C + UUID + owner + LSN in every block |
| unfinished deletes | orphan list in SB + inodes | orphan list | unlinked hash buckets in AGI |

Ideas borrowed, all reimplemented from their published descriptions:
* JBD2/ext3: physical journal, descriptor/commit/revoke records, revoke-aware three-pass
  recovery, ordered data mode, orphan list.
* XFS: allocation groups, and self-describing metadata headers (UUID-seeded checksum, block
  number, owner), extended here to every block type.
* ext4: extents with an in-inode root, `metadata_csum`-style CRC32C, hash-ordered readdir
  cookies, the compat/ro_compat/incompat feature scheme, lazy superblock counters.
* Fagin et al. 1979, "Extendible Hashing": the directory index.
* FFS (McKusick et al. 1984): spreading directories across cylinder groups.
* FNV-1a and splitmix64: the name hash.
* Slicing-by-4 CRC (Intel, Kounavis & Berry 2005).

## 13. Testing

`make fstest O=<dir>` builds everything into `$(O)/host/`. It runs the four test programs at
`TEST_LEVEL` (default `full`) with `-O2`, then again under AddressSanitizer + UBSan (quick
sizes), then the tool round trip (`tests/tools_test.sh`).

* `test_func`: every API call including the error cases; 1 MiB writes; 2 x 12000-block
  interleaved files (extent tree depth 2); sparse files up to 16 TiB; a 12000-entry directory
  (cookie stability under churn); a 20000-name directory past global depth 9 (external index);
  a 250-level-deep tree; rename edge cases; ENOSPC (fill blocks and inodes, delete, and check
  that every block and inode comes back); open-file holds; I/O error injection; backup
  superblock; journal wrap-around; read-only replay. Every test ends with fsck.
* `test_crash`: the crash harness. A write/flush-logging device; every write boundary;
  durable + all pending writes, plus random subsets (uniform, mostly-kept, journal-kept/
  others-dropped, all-but-one) with torn sectors. fsck runs on the *unrecovered* image as well
  as after recovery. The model oracle requires the state to be some S_k between the last sync
  and the operation in progress, with no stale data (the device is pre-filled with a marker)
  and synced operations durable. It runs scripted scenarios (fragmented delete via the orphan
  list, free+reuse for revokes, a big directory) and random workloads with commit intervals 1,
  4 and 32.
* `test_corrupt`: bit flips in every kind of metadata block (fsck must detect all of them; the
  library must return `KFS_ECORRUPT` on the read path; no sanitizer errors); corruption of the
  descriptor/image/commit of each transaction of a dirty log (replay must stop exactly there,
  and fsck must be clean).
* `test_model`: long random sequences against an in-memory reference model, with periodic
  remounts and fsck.
* Milestone 4: `test_func` has `test_owner_times` (set_creds, chown with KFS_ID_KEEP,
  utimens, set-ID and sticky bits kept, symlink owners, a crash image after sync, per-mount
  creds, EROFS). The model gained `chown`, `chmod` and `utimes` operations (8% of the random
  workload) and creates inodes with owners derived from the operation; the comparison
  checks uid, gid and permission bits of every inode and explicitly set times, so
  `test_model` and the random workloads of `test_crash` check them after every remount and
  every crash point. (Mutation check: a `kfs_chown` that mangles some uids is caught by
  `test_model` within its first seed.) `tools_test.sh` checks the ownership map of mkfs.

Mutation check of the harness: each of these deliberate bugs makes the crash test fail:
* removing the pre-commit flush;
* skipping revoke records;
* not zero-filling new partial blocks;
* reusing pending-free blocks;
* removing the checkpoint flush.

Removing the whole-transaction CRC check does not make it fail: that check duplicates the
per-record checksums.
