# VFS layer and shell file commands (milestone 2)

Files: `kernel/fs/vfs.c` (mounts, path walk, open files, cwd), `kernel/fs/k36fs_glue.c`
(block adapter, K36FS ops table, RTC clock, root selection, mkfs, device probing),
`kernel/include/kernel/vfs.h` (API), `kernel/shell.c` (line editor,
parser, redirection, scripts, help, system commands), `kernel/shell_fs.c` (file, text and disk
commands), `kernel/shell_edit.c` (`edit`), `kernel/include/kernel/shell_internal.h`.

## Layering

```
 shell commands (ring 0 today)          future: syscall layer (copy-in/out, per-process fdtable)
          \                                      /
           vfs.h  open/read/write/stat/mkdir/rename/opendir/chdir/... -> 0 or -errno
           vfs.c  mount table, vnode = (mount, ino), path walk, file objects, fd table, cwd
           struct vfs_fs_ops (per mount)  lookup getattr create mkdir symlink readlink link
                                          unlink rmdir rename read write truncate readdir
                                          sync statfs unmount
 k36fs_glue.c  ops -> kfs_* (inode based)   block adapter: block_device -> kfs_blockdev
 fs/k36fs/     the library (journal, allocation, on-disk format)
 kernel/block/   block.h (AHCI, NVMe, partitions, ramdisk)
```

### Block adapter
`struct adapter` wraps a `struct block_device` (whole disk or partition; 512- or 4096-byte
sectors) as a `struct kfs_blockdev` of 4096-byte blocks: block `b` is sectors
`b * (4096 / sector_size)`; requests are split into 64-block (256 KiB) pieces. `flush` calls
`block_flush` (FLUSH CACHE / NVMe Flush), which the journal uses as its ordering barrier, so
it is never skipped. Devices whose sector size does not divide 4096 are refused.

### Clock
At the first mount the CMOS RTC is read once (update-in-progress wait, read-until-stable, BCD
and 12-hour handling, century assumed 20xx, value assumed UTC) and converted to Unix seconds;
`vfs_now_ns()` = that base + `timer_ns()` since then. It is passed to `kfs_set_clock` and
used for `kfs_format`.

### Root selection (`vfs_mount_root`)
1. A GPT partition whose `part_type_guid` is `K36FS_GPT_TYPE_GUID` and whose superblock
   probes (`kfs_probe`); a typed partition without a superblock is logged.
2. Otherwise any block device (disk or partition) where `kfs_probe` succeeds. The FAT boot
   disk just fails the probe and is skipped silently.
3. Otherwise log `vfs: no K36FS volume found ...` and boot to the shell anyway; file
   commands answer `no filesystem mounted; see 'help mkfs'`.

`vfs_mount` logs `vfs: journal: recovered N transactions` when the library replayed any
(`kfs_statfs().journal_replayed_txns`) and the free space / inode counts.

## Path resolution
`walk(start, path, follow_last, &links)` in vfs.c:
- `/` starts at the root mount's root inode, anything else at the cwd vnode.
- Components are split on `/`; repeated slashes are ignored. Each component must be at most
  `VFS_NAME_MAX` (255) bytes, the whole path less than `VFS_PATH_MAX` (1024) bytes, an empty
  path is `ENOENT`.
- `.` stays; `..` asks the filesystem, except at a mount's root where it stays (so `/..` is
  `/`). Every intermediate component must be a directory (`ENOTDIR`).
- A symlink is followed when it is not the last component, or when `follow_last` is set, or
  when the path has a trailing slash after it. Its target is resolved recursively from the
  directory containing the link (absolute targets from the root). The count of links
  followed is shared across the whole resolution; past `VFS_SYMLOOP_MAX` (40) it fails with
  `ELOOP`.
- A trailing slash requires the final object to be a directory (`ENOTDIR`).

Operations that create or remove names use `walk_parent`: everything up to the last
component is resolved (following symlinks), the last component is returned as a name.
`"/"` gives an empty name, so `mkdir /` is `EEXIST`, `rmdir /` is `EBUSY`; `.` and `..` as
the last component give `EEXIST` (mkdir), `EINVAL`/`ENOTEMPTY` (rmdir), `EISDIR` (unlink).
`open(O_CREAT)` follows a symlink at the last component by hand, so creating through a
dangling symlink creates the link's target, like POSIX.

Other POSIX details: `rename` onto itself (same inode) does nothing; a directory cannot be
renamed into its own subtree (`EINVAL`, checked by walking `..` from the destination
parent); file-over-directory is `EISDIR`, directory-over-file `ENOTDIR`; `link` to a
directory is `EPERM` and does not follow a final symlink (Linux `linkat` default).

## Open files and descriptors
- `struct vfs_file` (pool of `VFS_MAX_FILES`): vnode, offset (the readdir cookie for
  directories), flags, refcount. `vfs_dup` shares one object, as `dup(2)` does.
- `struct vfs_fdtable` maps small integers to file objects. There is one kernel table now
  (`fdt` points at it); when processes arrive each gets its own table and `fdt` becomes
  `current->fdtable`. Nothing else in the API changes.
- Flags: `O_RDONLY/O_WRONLY/O_RDWR`, `O_CREAT` (+ `O_EXCL`), `O_TRUNC`, `O_APPEND` (offset set
  to the size before every write), `O_DIRECTORY`, `O_NOFOLLOW`. Read on a write-only fd or
  write on a read-only fd is `EBADF`; opening a directory for writing is `EISDIR`.
- Directories: `vfs_opendir` returns an fd; `vfs_readdir` returns entries including `.` and
  `..` (a `getdents` syscall would loop over it).
- cwd is held as a vnode, not a string; `vfs_getcwd` rebuilds the path by walking `..` and
  looking each directory up in its parent (cached until the namespace changes). Renaming an
  ancestor of the cwd therefore keeps `pwd` correct.

### How a syscall layer sits on top
Each `sys_*` validates and copies user pointers (path strings up to `VFS_PATH_MAX`, buffers
in bounded chunks), switches `fdt`/cwd to the calling process, calls the matching `vfs_*`,
and returns its value unchanged: errors are already negative Linux errno numbers
(`ENOENT` = 2 ...), and `struct vfs_stat` maps field-for-field onto `struct stat`.
Things to add then: locking (one mutex per mount is enough with the library's
single-threaded design), per-process cwd, `O_CLOEXEC`, `fchdir`, `*at()` variants (walk
already takes a start vnode), and orphan inodes for unlink-while-open.

### Mounts
`struct vfs_mount` holds the ops table, fs/glue private pointers, block device and root
inode; there are `VFS_MAX_MOUNTS` slots and `struct vfs_fstype` describes a filesystem type
(probe + mount). Only the root mount and only K36FS exist in milestone 2; mounting on a
subdirectory would add a "covered vnode" to the mount and a check in `vn_lookup`.

### Errors
`map_err` in the glue passes K36FS errors through (they are Linux errno values), turns
`KFS_ECORRUPT` into `EIO` and logs `vfs: K36FS reported on-disk corruption`, and
`KFS_EBADFS` into `EINVAL`. `vfs_strerror` gives the glibc wording.

## Shell
- Parsing: words split on blanks; `'...'` literal, `"..."` with `\"` and `\\`, backslash
  escapes outside quotes; `;` separates commands; `>` / `>>` redirect output (`cmd>f` works
  too); `#` at the start of a word starts a comment.
- Output: every command prints through `sh_write`/`sh_printf`, which go either to the console
  or to the redirection fd (`O_WRONLY|O_CREAT|O_TRUNC` or `O_APPEND`). Errors use `sh_err`
  and always reach the console, like stderr. A pager (`--More--`: space, enter, q) is used
  by `more`, `hexdump`, `help -a` and the editor's `p` when output is the console and no
  script is running.
- Ctrl+C: commands that loop (cat, more, cp, rm -r, du, wc, head, tail, hexdump, sleep,
  scripts) call `sh_interrupted()` between chunks; it polls the keyboard and UART and keeps
  other keys for the line editor.
- Tab completes command names in command position and paths elsewhere (one match is
  inserted with `/` or a space, several are reduced to the common prefix, otherwise listed).
- Prompt: `kern36:/etc> ` (cwd shortened to its tail when longer than a third of the screen).
- Scripts: `sh FILE` / `source FILE` run each line through the same parser (max 8 levels,
  256 KiB, lines up to 1023 characters). At boot the shell prints `/etc/motd` and runs `/etc/rc` if they exist.
- `reboot` and `halt` unmount the root filesystem first.

## Command reference
| Group | Command | Notes |
|---|---|---|
| Shell | `help [-a\|CMD]`, `sh FILE`, `source FILE`, `echo [-n]`, `clear`, `history`, `sleep N` | |
| Files | `ls [-l] [-a] [-1] [-d] [PATH...]` | sorted; columns on the console, one per line when redirected; `-l`: mode, links, uid, gid, size, mtime (UTC, long-iso), name, `-> target` |
| | `cd [DIR]`, `pwd` | `cd` alone goes to `/` |
| | `touch FILE...` | creates; on an existing file truncates to the same size to refresh mtime |
| | `mkdir [-p] DIR...`, `rmdir DIR...` | |
| | `rm [-r] [-f] PATH...` | refuses `.`, `..`, `/` |
| | `cp [-r] SRC... DEST` | 64 KiB chunks; `-r` copies symlinks as symlinks; refuses copying a directory into itself and a file onto itself |
| | `mv SRC... DEST`, `ln [-s] [-f] TARGET [LINK\|DIR]` | |
| | `stat PATH...` | GNU-like, does not follow a final symlink |
| | `du [-s] [-h] [PATH...]` | allocated size in KiB |
| Text | `cat`, `more`, `head [-n N]`, `tail [-n N]` (also `-N`), `wc [-l] [-w] [-c]` | no stdin yet: a file operand is required |
| | `hexdump [-C] [-s OFF] [-n LEN] FILE` | canonical `hexdump -C` layout, `*` for repeated lines, paged |
| | `write [-a] FILE TEXT...` | writes TEXT + newline; `\n` and `\t` expanded |
| | `edit FILE` | `p [N [M]]`, `a`, `i N`, `r N`, `d N [M]`, `w`, `q`, `q!`, `wq`, `h`; input ends with `.` |
| Disks | `lsblk` | disks and partitions, size, sector size, detected content (k36fs, fat, gpt, efi-system), mount point, model |
| | `df [-h] [-k] [-i]`, `sync`, `mount [-r] [DEVICE]`, `umount [/\|DEVICE]` | `mount` alone lists mounts with journal info |
| | `mkfs [-L LABEL] DEVICE` | requires typing `yes`; refuses a mounted device, the disk holding the mounted volume, read-only devices, and FAT / EFI-system disks |
| | `mkram MIB` | RAM disk for experiments |
| System | `uname cpuinfo mem mmap lspci acpi fbinfo font colors date uptime crash reboot halt` | from milestone 1 |

## Limitations (milestone 2)
- (Milestone 2; since then `/boot` (FAT32, `mountboot`) and `/home` (a second K36FS volume labelled `k36-home`, `mounthome`; the root selection skips that label) are mounted too.) Only one mount, at `/`; only K36FS. (Milestone 2. Permission checks arrived in milestone 4: docs/security.md; the kernel shell runs as root.)
- Unlinking (or renaming over) a file that is open and has no other link is refused with
  `EBUSY`, because the library has no orphan-inode list; `rmdir` of the cwd is refused too.
  Only the shell holds fds today and it closes them after each command, so this is rarely
  visible.
- No standard input: `cat`, `wc` etc. need file operands; no pipes.
- Timestamps assume the RTC holds UTC; `touch` cannot set arbitrary times (no `utimes` in the
  library). `du` counts hard-linked files once per link.
- The line editor keeps the input on one screen row, so commands (and `edit` lines) are
  limited to the screen width minus the prompt (about 150 characters on a 1280-pixel-wide
  screen). Script lines can be up to 1023 characters, so very long paths are best handled
  through a script or Tab completion.
- File data writes are not journaled by K36FS's metadata journal guarantees beyond what the
  library documents; `sync` (or `umount`, `reboot`, `halt`) makes everything durable.

## Testing notes
- Drive the shell over serial for long sessions: run QEMU with
  `-serial unix:/tmp/x.sock,server=on,wait=on` and talk to the socket. Keep reading the
  socket continuously: QEMU sends serial output one byte per write, an unread unix socket
  fills after a few hundred bytes and then the guest UART stalls (input appears "lost").
- Crash testing: run a workload script (`sh FILE` with many mkdir/cp/mv/rm lines), SIGKILL
  QEMU (or monitor `quit`) at random moments, then `fsck.k36fs IMAGE` on the host and boot
  again: the mount logs `vfs: journal: recovered N transactions`, the tree reads back, and
  fsck is clean after a clean `umount`.
- `fsck.k36fs` on an image whose journal still holds committed, un-checkpointed
  transactions can report `superblock free block count X, actual Y`: the superblock's free
  counter is only brought up to date at checkpoint. A kernel mount recomputes it (df shows the
  "actual" value) and fsck is clean after `umount`. Run `umount`, `reboot` or `halt` before
  inspecting an image if you want fsck to show no findings.
