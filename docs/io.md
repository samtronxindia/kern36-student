# The I/O subsystem (milestone 3)

Everything between a user program's `read(fd, buf, n)` and a driver: per-process descriptor
tables, open file descriptions, the VFS on top of K36FS, every file-related system call,
pipes, the terminal and its line discipline, and the device files under `/dev`.
Milestone 2's VFS notes (path walk details, K36FS glue, kernel shell) are in `docs/vfs.md`.

| File | What it is |
|---|---|
| `kernel/include/kernel/file.h` | struct file, struct file_ops, io_buf, descriptor table, I/O context: the internal API |
| `kernel/include/kernel/uapi_io.h` | Linux x86_64 ABI: flag values, ioctl numbers, struct stat/statfs/termios/... |
| `kernel/fs/vfs.c` | mounts, path resolution, namespace operations, the kernel's `vfs_*` convenience API |
| `kernel/fs/file.c` | open file descriptions; file operations of regular files, directories, O_PATH |
| `kernel/fs/fdtable.c` | descriptor tables, the per-process I/O context, the `io_proc_*` hooks |
| `kernel/fs/kfile.c` | descriptor-less file access for the ELF loader |
| `kernel/fs/sys_fd.c`, `sys_path.c`, `sys_kinfo.c` | the system calls (owner I in `syscall_list.h`) |
| `kernel/fs/k36fs_glue.c` | VFS ops -> K36FS library (now also hold/release/chmod) |
| `kernel/ipc/bounded_buffer.[ch]` | **the pipe's producer/consumer core** (Project 6; in the student tree the `.c` ships only as a prebuilt object) |
| `kernel/ipc/pipe.c` | pipe(2) plumbing around the bounded buffer |
| `kernel/tty/ldisc.[ch]` | **the line discipline**: pure code, host-testable |
| `kernel/tty/tty.c` | the terminals tty1..tty4 (virtual consoles): input routing, wait queues, ioctls, output |
| `kernel/drivers/vtemu.[ch]` | one console's screen: terminal emulator on a cell grid (pure code, host-tested) |
| `kernel/drivers/vtkeys.c`, `kernel/include/kernel/vt.h` | which keys switch consoles (pure code, shared by the PS/2 and USB drivers) |
| `kernel/dev/devices.c`, `devfs.c` | /dev/null, zero, full, random, urandom, kmsg, tty, console, tty1..tty4, block devices; the devfs filesystem |
| `kernel/include/kernel/{tty,pipe,dev,kinfo}.h` | small public headers |
| `kernel/tests/io/` | test programs, QEMU drivers, host unit tests (see "Testing") |
| `kernel/tests/vt/` | virtual consoles: host unit tests, PS/2 and USB-only QEMU runs with sendkey + screendump |

## 1. Descriptors, open file descriptions, inodes

Three different things are easy to confuse:

* a **descriptor** is a small integer, private to one process: an index into its
  descriptor table. The only per-descriptor state is the `FD_CLOEXEC` flag.
* an **open file description** (`struct file`) is created by every successful `open()`
  (or `pipe()`). It holds the **file offset**, the **status flags** (`O_APPEND`,
  `O_NONBLOCK`, the access mode), a pointer to its **file operations**, and what it refers
  to. Several descriptors may point at one description: `dup()` within a process, `fork()`
  across processes. They then share the offset.
* the **object** itself: an inode on a mounted filesystem (a *vnode* = mount + inode
  number), a pipe, the terminal, a device. Several descriptions may refer to one inode
  (two separate `open()`s): each has its own offset.

```
 process A (parent)                    process B (child, after fork)
 fd table                              fd table
 +---+                                 +---+
 | 0 |---------+--------------------------| 0 |      fork copies the table: both point at
 | 1 |---------+                       +--| 1 |      the SAME descriptions (refcount 6 for
 | 2 |---------+                       |  | 2 |      the console description below)
 | 3 |----+    |                       |  | 3 |----+
 | 4 |--+ |    v                       |  | 4 |--+ |
 +---+  | |  struct file  "console"  <-+  +---+  | |
        | |  refs=6 off=- ops=tty                | |
        | +-> struct file  refs=2  off=4096 <----|-+   <- shared offset: a read by A moves
        |     flags=O_RDWR ops=reg  vn=(/, 57)   |       B's position too
        +---> struct file  refs=2  off=0   <-----+   <- fd 4 = dup(3) made BEFORE the fork?
              flags=O_RDONLY ops=reg vn=(/, 57)      no: a second open() of the same file:
                       \             /               its own offset, same inode
                        v           v
                      inode 57 on the K36FS mount (held twice: kfs_inode_hold)
```

`fork()` (`io_proc_fork`) copies the table entry by entry and takes one more reference on
each description; it copies the cwd (holding it) and the umask. `exec()`
(`io_proc_exec`) closes the descriptors marked `FD_CLOEXEC`. `exit()` (`io_proc_exit`)
closes everything and releases the cwd. A description is freed by the *last* `file_put()`:
that calls `ops->release` (the pipe end closes, the terminal detaches...) and releases the
inode. Every system call also holds a reference while it runs (`fd_get` ... `file_put`), so
a description cannot disappear under a sleeping `read()`.

Descriptor tables start with 16 slots and double on demand up to `FD_LIMIT` = 1024 (=
`VFS_FD_MAX` = RLIMIT_NOFILE); `open()` returns the lowest free one (EMFILE past the limit).
Open descriptions are allocated from the heap, at most `FILE_MAX` = 8192 system-wide
(ENFILE). The milestone-2 static limits (64 open files, 32 descriptors) are gone.

### The I/O context and the "current context"
Each process has one opaque `struct io_ctx` (descriptor table, cwd, umask, controlling
terminal) that the process core stores and hands back through `proc_io_state()`.
`io_ctx_current()` returns the running process's context, or a static **kernel context**
when there is no process (boot, the kernel shell fallback). Every path operation resolves
relative paths from `io_ctx_current()->cwd`, and the kernel's `vfs_open()/vfs_read()/...`
convenience API uses the current context's table, so the kernel shell kept working
unchanged. `io_proc_create_init()` gives PID 1 descriptors 0, 1, 2 on ONE description of
the console terminal, opened directly (not through `/dev`, so init does not pin devfs).

The cwd is held as a vnode, not a string. `cwd.m == NULL` means "the root directory" and
pins nothing (init and kernel threads start like that); after `chdir()` the directory's
inode is held. `getcwd()` rebuilds the path by walking `..` and is cached per context until
the namespace changes (`vfs_ns_gen`).

## 2. The file operations table

```c
struct file_ops {
    int64_t (*read)(struct file *, struct io_buf *, uint64_t *off);
    int64_t (*write)(struct file *, struct io_buf *, uint64_t *off);
    int64_t (*lseek)(struct file *, int64_t off, int whence);   /* NULL: ESPIPE */
    int (*ioctl)(struct file *, unsigned long cmd, unsigned long arg); /* NULL: ENOTTY */
    int (*stat)(struct file *, struct vfs_stat *);              /* objects without an inode */
    int (*poll)(struct file *);              /* ready events now; NULL: always ready */
    int (*readdir)(struct file *, struct vfs_dirent *);         /* directories only */
    int (*truncate)(struct file *, uint64_t);
    void (*release)(struct file *);          /* last reference gone */
};
```

| object | ops | notes |
|---|---|---|
| regular file | `vfs_reg_fops` (file.c) | 64 KiB bounce-buffer chunks, O_APPEND, SEEK_DATA/HOLE |
| directory | `vfs_dir_fops` | read = EISDIR; offset = the filesystem's readdir cookie |
| O_PATH | `vfs_path_fops` | only fstat, fchdir, *at() dirfd |
| pipe ends | `pipe_read_fops`, `pipe_write_fops` (pipe.c) | blocking, poll, FIONREAD |
| terminals tty1..tty4, console | `tty_fops` (tty.c) | line discipline, termios and VT ioctls |
| /dev/null, zero, full, random, urandom, kmsg | devices.c | |
| block device | `blk_fops` (devices.c) | byte-addressed, read-modify-write of partial sectors |

`struct io_buf` describes the caller's buffer and whether it is user memory: the same
`read` implementation serves a system call (copies with `copy_to_user`) and the kernel
shell or the ELF loader (plain `memcpy`).

## 3. The life of a `read()`

```
user:   n = read(3, buf, 100000)               (musl: syscall instruction, RAX = 0)
P core: syscall entry -> syscall_dispatch(0, 3, buf, 100000, ...)        kernel/syscall/table.c
I/O:    sys_read -> rw()                                                  kernel/fs/sys_fd.c
          f = fd_get(3)            descriptor -> struct file, refs++      kernel/fs/fdtable.c
          io_buf { buf, 100000, user = 1 }   (count capped at 0x7ffff000 like Linux)
          file_read_at(f, &b, NULL)          checks O_WRONLY/O_PATH -> EBADF   kernel/fs/file.c
            f->ops->read(f, &b, &f->off)     = reg_read
              loop: kfs read of <= 64 KiB at *off into a kmalloc'd bounce buffer
                m->ops->read = g_read                                     kernel/fs/k36fs_glue.c
                  kfs_read(fs, ino, off, buf, n)  block map, cache        fs/k36fs/file.c
                    adapter ad_read -> block_read(dev, lba, count)        kernel/block/block.c
                      AHCI/NVMe command, polled until done                kernel/drivers/ahci.c
              iobuf_put -> copy_to_user(buf + done, bounce, n)   (EFAULT if unmapped)
              *off += n; stop on a short read (end of file)
          file_put(f)
        return bytes read -> RAX
```

For a pipe, `f->ops->read` is `pipe_read` -> `bb_read`, which may sleep; for the terminal
it is `tty_read`, which sleeps on the terminal's wait queue until the line discipline has a
line. Errors are negative Linux errno values all the way down: K36FS's are already Linux
numbers (`map_err` handles the two that are not).

## 4. Paths, mounts, `*at()`

The milestone-2 resolver is unchanged in spirit (see `docs/vfs.md`): components, symlinks
(40 max), trailing slashes, `walk_parent` for namespace operations. New:

* **Start directory.** Every operation takes a start vnode: `AT_FDCWD` -> the context's cwd,
  otherwise the directory open on `dirfd` (ENOTDIR if it is not one, EBADF if not open).
  Absolute paths ignore `dirfd`, as on Linux. All `*at()` calls are thin wrappers;
  `AT_SYMLINK_NOFOLLOW`, `AT_REMOVEDIR`, `AT_SYMLINK_FOLLOW` (linkat), `AT_EMPTY_PATH`
  (newfstatat, utimensat, fchownat) and `AT_EACCESS` (faccessat: effective instead of real
  ids) are supported.
* **Mount points.** A mount other than the root records the directory it covers
  (`parent`, `covered`). The walk switches to the mount's root when a lookup lands on a
  covered directory, and `..` at a mount's root continues from the covered directory, so
  `cd /dev; cd ..` and `getcwd` work. A covered directory cannot be removed or renamed
  (EBUSY); `rename`/`link` across mounts is EXDEV.
* **Unmounting.** Each mount counts the open descriptions and working directories inside it
  (`refs`). `umount` is EBUSY while anything else is open there; the caller's own cwd (and
  the kernel context's) are reset to the root. Unmounting `/` first detaches an idle devfs;
  mounting `/` mounts devfs on `/dev` again. `mount(2)` mounts a K36FS block device
  (`/dev/NAME` or `NAME`) on `/` or on any directory; `MS_RDONLY` is honoured, remount,
  bind and move are EINVAL.

### Unlink while open
Opening a file (or `chdir` into a directory) calls `vn_hold` -> `kfs_inode_hold`. Removing
the last name of a held inode does not free it: the library parks it on its on-disk orphan
list with `nlink` 0; reads and writes through open descriptors keep working, `fstat` shows
`st_nlink == 0`, and the last `file_put` -> `kfs_inode_release` frees it (after a crash,
the next mount does). The milestone-2 EBUSY rules (unlink of an open file, rmdir of the
cwd) are gone: `rmdir` of a process's cwd succeeds and its `getcwd` then fails with ENOENT,
like Linux.

## 5. Pipes: a bounded buffer

`kernel/ipc/bounded_buffer.c` is the classic producer/consumer solution with one mutex and
two condition variables (`<kernel/sched.h>`), kept separate from descriptor plumbing because it
is Project 6: students write their own version in `kernel/labs/lab6_sync.c`, and in the student
tree this file ships only as `prebuilt/kernel/ipc/bounded_buffer.o`:

```c
int64_t bb_read(bb, out, nonblock):
    mutex_lock(&bb->lock);
    while (bb->count == 0) {                 /* WHILE: re-check after every wake-up */
        if (bb->writers == 0) -> return 0    /* empty and no writer left: end of file */
        if (nonblock)         -> return -EAGAIN
        if (cv_wait_intr(&bb->not_empty, &bb->lock) < 0) -> return -EINTR
    }
    take min(count, wanted) bytes from the ring; cv_broadcast(&bb->not_full);
    mutex_unlock(&bb->lock);
```

`bb_write` is the mirror image with two pipe rules added: a write of at most `PIPE_BUF`
(4096) bytes waits until *all* of it fits, so it is never interleaved with another writer's
data; a larger write takes whatever room there is and may be split. With no reader left the
write fails with EPIPE and `pipe.c` sends SIGPIPE to the writer (Linux semantics: also when
part of the data was written). The buffer holds `PIPE_BUFFER_SIZE` = 16 KiB (Linux: 64 KiB).

`readers` / `writers` count open *descriptions* of each end: a reader sees end-of-file only
when every copy of every write end, in every process, has been closed. This is why a shell
must close unused pipe ends after `fork()` - the test `test_pipeline` does exactly that.

## 6. The terminals: four virtual consoles

kern36 has four terminals, tty1 ... tty4, the **virtual consoles** (as on Linux). They
share one screen and the keyboards; one of them, the *active* console, is shown and gets
the keys. Each is a complete terminal: its own line discipline (termios, edit buffer, read
queue), foreground process group, session, window size, and its own screen contents.

```
                 +-------------------- struct tty ttys[4] (tty.c) ------------------+
 PS/2 / USB key  |  tty1 (= console)    tty2              tty3            tty4      |
   -> driver ----+-> ldisc             ldisc             ldisc           ldisc      |
   (to the ACTIVE|   pgrp, sid, ws      pgrp, sid, ws     ...             ...       |
    console)     |     |  output          |                                         |
 serial byte ----+-> tty1 only            v                                         |
                 +-----|------------------|-----------------------------------------+
                       v                  v
 console.c:     struct vt_emu vts[0]   vts[1]  ...  (vtemu.c: cells, cursor, colours,
                       |  \--> serial port (tty1's output is mirrored)    escape parser)
                       v
                 only the active console's cells are drawn on the framebuffer
 Alt+F1..F4, Ctrl+Alt+F1..F4, Alt+Left/Right -> driver -> vt_key_action (vtkeys.c)
     -> keyboard_switch -> kbd_switch (tty.c) -> console_vt_switch: redraw the whole screen
```

* **Screens.** The framebuffer console (`kernel/drivers/console.c`) keeps one
  `struct vt_emu` per console (`kernel/drivers/vtemu.c`, pure code with a host unit test):
  a cell grid plus the cursor, colours and the escape sequence being parsed. Output to a
  console only changes its cells; `render()` draws the active console's cells, diffed
  against what is on the screen. `console_vt_switch()` forgets what is drawn and redraws
  everything from the new console's cells. Console 0's grid is in .bss (the console works
  before the memory manager); the others are allocated by the first open of a terminal.
* **Keys.** Both keyboard drivers (`ps2kbd.c`, `usb/hid.c`) translate their scan codes and
  modifier state into the abstract keys of `<kernel/vt.h>` and ask `vt_key_action()`
  whether this is a switch key: Alt (either) + F1..F12, Ctrl+Alt+F1..F12, Alt+Left /
  Alt+Right (also keypad 4/6 with Num Lock off), not with a GUI key held. A switch key
  produces no bytes; the driver calls `keyboard_switch()`, the terminal layer's hook,
  which picks the target (`vt_action_target`: console N if it exists, previous / next
  with wrap-around) and switches. The modifier state stays in the driver and is shared by
  all consoles, so the release of Alt after a switch is seen normally (USB reports carry
  the whole modifier state anyway). Ordinary keys go to `kbd_input()`, which feeds the
  ACTIVE console's line discipline; keys typed on a console nobody has open are dropped.
* **The serial line** is tty1's: its input always goes to tty1 (whichever console is
  shown) and tty1's output is copied to it, exactly as with the single terminal before,
  so every test that drives kern36 over the serial port (`user/tools/k36serial.py`) sees
  one login and one shell as always.
* **Kernel messages** (the printk sink) go to console 0 = tty1, plus the serial port. A
  panic switches to tty1 first.
* **Devices.** `/dev/tty1` ... `/dev/tty4` are 4,1 ... 4,4 (root:tty 0620, like
  `/dev/console`); `/dev/console` (5,1) is tty1; `/dev/tty` (5,0) opens the caller's
  controlling terminal (`io_ctx.ctty`), ENXIO without one. `k36_procinfo.tty` is the
  number of the controlling terminal (1 = tty1, 0 none), shown by `ps` as `tty1`.
* **init** opens the terminal named by an inittab entry's ID (`tty2:respawn:/bin/login`),
  after `setsid()`, on descriptors 0-2, and makes it the controlling terminal
  (`TIOCSCTTY`). When the last description of a terminal closes (its user logged out) the
  terminal forgets its session, foreground group and typed-ahead input and returns to the
  default termios, so a program that died in raw mode does not spoil the next login.
* **Switching from programs**: Linux's VT ioctls on any terminal descriptor:
  `VT_GETSTATE` (active console, bitmap of open ones), `VT_ACTIVATE` (switch),
  `VT_WAITACTIVE` (sleep until a console is shown), `VT_OPENQRY`. `chvt N` and `chvt -q`
  use them; any user may switch (Linux: the console's owner or CAP_SYS_TTY_CONFIG).
* **Pacing** (docs/tracing.md section 12): switching happens in the keyboard interrupt and
  keys reach the active console's line discipline from the interrupt too, so a viewer on
  tty2 receives its keys and switching works while the system is held for a program on
  tty1 (`kernel/tests/vt` checks it with `narrate -S -p PID`).

What every console does with its input and output is the same as before:

```
 PS/2 key -> IRQ1 -> ps2kbd decodes (scan code set 1, ANSI sequences for arrows)
 USB key  -> xHCI interrupt -> hid.c decodes the report (same bytes)
                       -> keyboard input hook = kbd_input (tty.c): Backspace '\b' -> DEL,
                          Enter '\n' -> CR (what a terminal sends; ICRNL makes it NL)
 serial byte -> IRQ4 (16550 receive interrupt) -> ser_input (tty.c): always tty1
              (no IRQ? the 1 kHz timer tick polls the keyboard and the UART instead)
     -> ldisc_receive(c) of that console  [interrupts off]
          ISTRIP, IGNCR/ICRNL/INLCR
          ISIG:  ^C -> SIGINT, ^\ -> SIGQUIT to the foreground process group
                 (signal_send_pgrp, safe in interrupt context); input flushed unless
                 NOFLSH; ^Z recognised but no SIGTSTP (no job control stop yet)
          ICANON: edit buffer; DEL erases ("\b \b", tabs and ^X correctly), ^U kills,
                  ^W erases a word, ^V quotes, ^R reprints; NL/EOL/EOL2 or ^D completes
                  the line -> read queue as one line record (^D on an empty line = EOF)
          non-canonical: byte goes straight to the read queue
          ECHO / ECHOE / ECHOK / ECHOKE / ECHOCTL / ECHONL -> output post-processing
     -> wake readers (wq_wake_all) and pollers (io_poll_wake)

 read(0, ...) -> tty_read: interrupts off; canonical: sleep until a line (or EOF) is queued,
 return at most one line. Non-canonical (POSIX 11.1.7): VMIN=0,VTIME=0 never blocks;
 VMIN=0,VTIME>0 waits at most VTIME/10 s; VMIN>0,VTIME=0 waits for min(VMIN, n) bytes;
 VMIN>0,VTIME>0 waits for the first byte, then uses VTIME as an inter-byte timer.
 O_NONBLOCK: EAGAIN. A signal ends the sleep: EINTR.

 write(1, ...) -> tty_write: 256-byte chunks, OPOST/ONLCR/OCRNL/ONOCR/ONLRET, then that
 console's screen (drawn only while it is shown) and, for tty1, the serial port (raw:
 serial_write_raw, no second CR).
```

The framebuffer console defers the wrap at the last column (VT100 "last column flag", like
xterm and Linux): full-screen programs that fill a row and then send `\r\n` (kilo's status
bar) would otherwise scroll the screen on every redraw.

The line discipline (`ldisc.c`) is pure code with two callbacks (`out` for echo, `sig` for
signals), which is how the host unit tests drive it. The shared state is touched by the
interrupt handlers, so `tty.c` accesses it only with interrupts disabled and sleeps with
the `wq_sleep` pattern of `sched.h` (check and sleep atomically).

ioctls: TCGETS, TCSETS, TCSETSW, TCSETSF (flush input), TIOCGWINSZ (from
`console_get_size`, unless TIOCSWINSZ set one; a change sends SIGWINCH), TIOCSWINSZ,
TIOCGPGRP, TIOCSPGRP, TIOCSCTTY, TIOCNOTTY, TIOCGSID, FIONREAD, TCFLSH, TCSBRK/TCXONC
(no-ops: output is synchronous), TIOCOUTQ (0), VT_GETSTATE, VT_ACTIVATE, VT_WAITACTIVE,
VT_OPENQRY; FIONBIO, FIOCLEX, FIONCLEX are generic.
The first process that uses the terminal becomes its session and foreground group, unless
TIOCSCTTY/TIOCSPGRP say otherwise (the userland shell uses `tcsetpgrp` per job).

The terminals take the keyboards and the serial port when the first of them is opened
(init's fds 0-2) and give them back when the last description of the last one closes, so
the kernel shell can run again if init fails (the switch keys do nothing then). Kernel messages (`kprintf`) still go straight to the console and the
serial port; they never touch the terminal's state, but they can appear in the middle of a
line being typed (as on Linux; ^R reprints the line).

## 7. Device files

`/dev` is **devfs** (`kernel/dev/devfs.c`), a tiny read-only filesystem mounted on the root
filesystem's `/dev` directory (created at mount time if missing and the root is writable).
I chose a real mount over a special `/dev` prefix in the resolver: lookup, `getdents64`,
`stat`, `cd /dev`, `..` all work through the ordinary code. Nodes are generated, not stored:

| node | type | dev | behaviour |
|---|---|---|---|
| null | c | 1,3 | reads EOF, swallows writes |
| zero | c | 1,5 | zeros (at most 1 MiB per read) |
| full | c | 1,7 | reads zeros, writes fail ENOSPC |
| random, urandom | c | 1,8 / 1,9 | xoshiro256** reseeded from the TSC - NOT cryptographic |
| kmsg | c | 1,11 | each write goes to the kernel log; reads return EOF |
| tty1 ... tty4 | c | 4,1 ... 4,4 | the virtual consoles (section 6) |
| tty, console | c | 5,0 / 5,1 | the caller's controlling terminal (ENXIO if none) / tty1 |
| ahci0, ahci0p1, nvme0n1, ram0, ... | b | 8,N | block device N; read/write/lseek, BLKGETSIZE64, BLKSSZGET; writing to a device that holds a mounted filesystem is EBUSY |

Opening any node with S_IFCHR/S_IFBLK (on any filesystem) goes to `dev_open(rdev)`, which
picks the operations by major number; `st_rdev` uses the Linux dev_t encoding, so
`major()/minor()` and `ls -l` show `1, 3`. Milestone 4: every node is owned by root; the
memory devices and `tty` are 0666, `kmsg` 0644 (only root writes the kernel log), `console`
and `tty1`..`tty4` 0620 root:tty (gid 5), block devices 0600 (raw disk access is root's alone); the normal
open-time permission check applies, and chmod/chown on devfs nodes fail with EPERM
(docs/security.md).

## 8. poll

A process sleeps on only one wait queue at a time, so `poll()` cannot sleep on every file's
queue. Instead there is one global poll wait queue: whatever changes readiness (pipe
read/write/close, terminal input, termios change) calls `io_poll_wake()`, and every poller
wakes, re-checks all its descriptors (`ops->poll`, which never blocks) and sleeps again
(with the remaining timeout). Simple and correct; with many pollers it wakes too many
processes ("thundering herd") - a per-file list of poll entries would fix that.
Regular files, directories and memory devices are always ready; a bad descriptor reports
POLLNVAL; a pipe without writers POLLHUP, without readers POLLERR.

## 9. Concurrency

There is one CPU and kernel code is not preempted (see `kernel/include/kernel/proc.h`).
The filesystem code never sleeps (disk I/O is polled), so a VFS operation runs to completion
and the mount table, descriptor tables and open descriptions need no locks. The pipe uses a
real mutex and condition variables because its operations sleep in the middle. The
terminal shares state with interrupt handlers and uses `irq_save`/`irq_restore`. If a
filesystem operation ever sleeps (asynchronous disk I/O, SMP), a per-mount mutex in the
glue is the first lock to add.

## 10. System calls (owner I)

All take Linux x86_64 arguments and return Linux errno values; user memory is touched only
through `<kernel/uaccess.h>`; paths are copied in first (ENAMETOOLONG at 1024 bytes,
255 per component).

read write readv writev pread64 pwrite64 open openat creat close lseek stat lstat fstat
newfstatat access faccessat getdents64 dup dup2 dup3 pipe pipe2 fcntl ioctl poll getcwd chdir
fchdir mkdir mkdirat rmdir unlink unlinkat rename renameat link linkat symlink symlinkat
readlink readlinkat chmod fchmod fchmodat chown fchown lchown umask truncate ftruncate fsync
fdatasync sync utimensat statfs fstatfs mount umount2 k36_kinfo; milestone 4 added fchownat.
Every path operation is permission-checked by `kernel/fs/perm.c` (docs/security.md,
section 3).

Notes:
* `open`: O_CREAT/O_EXCL/O_TRUNC/O_APPEND/O_DIRECTORY/O_NOFOLLOW/O_CLOEXEC/O_NONBLOCK,
  O_PATH; O_NOCTTY, O_LARGEFILE, O_SYNC... accepted; O_TMPFILE is EOPNOTSUPP; FIFOs cannot
  be opened by name (there is no mkfifo). The umask applies to open(O_CREAT) and mkdir.
* `fcntl`: F_DUPFD, F_DUPFD_CLOEXEC, F_GETFD, F_SETFD, F_GETFL (reports O_LARGEFILE like
  Linux), F_SETFL (O_APPEND, O_NONBLOCK...). Record locks: F_SETLK/F_SETLKW succeed without
  locking anything, F_GETLK always reports "unlocked".
* `access`/`faccessat`: the full permission check (search on every directory, then the
  requested rwx bits) with the **real** uid/gid (`perm_use_real_ids`), or the effective ones
  with AT_EACCESS; EROFS for W_OK on a read-only mount (devices excepted).
* `chown`/`fchown`/`lchown`/`fchownat`: real (milestone 4). Root may give a file to anyone;
  the owner may change only the group, to one of its own groups; EPERM otherwise. An
  ownership change of a non-directory clears S_ISUID (and S_ISGID with group x). Uses the
  `chown` op of `vfs_fs_ops` (`kfs_chown`).
* `utimensat`/`futimens`: real (milestone 4, `utimens` op, `kfs_utimens`; ctime becomes
  now). Explicit times: owner or root (EPERM); NULL / UTIME_NOW: also anyone with write
  permission (EACCES); UTIME_OMIT keeps a field; both OMIT is a no-op. Times before 1970
  are EINVAL (K36FS stores unsigned nanoseconds).
* `chmod` family: owner or root (EPERM); a non-root caller outside the file's group cannot
  set S_ISGID (dropped). `mount`/`umount2`: root only.
* New inodes are owned by the caller's effective uid and its effective gid (or the parent's
  gid in a set-group-ID directory): `set_creds` op -> `kfs_set_creds` before the create, so
  owner and inode are one journal transaction. A non-root `write` to a set-ID executable
  clears the set-ID bits first (`reg_write`).
* `fsync`/`fdatasync`: commit the whole volume (one journal per volume); EINVAL for pipes
  and terminals, a cache flush for block devices.
* `statfs`: `f_type` 0x4b333646 ("K36F") for K36FS, 0x1373 for devfs.
* `k36_kinfo(what, buf, cap)` (kern36 extension, `kernel/include/kernel/kinfo.h`): text
  like snprintf (returns the full length): 1 block devices, 2 mounts, 3 PCI, 4 meminfo,
  5 firmware memory map, 6 I/O statistics (open descriptions, terminal counters, free
  memory) used by the leak test; 15 CPU time and load, 16 per-process state and CPU time
  (both produced by the process core, `kernel/proc/acct.c`, for `top`).

## 11. Limits

| limit | value |
|---|---|
| descriptors per process | 1024 (`FD_LIMIT` = `VFS_FD_MAX`) |
| open descriptions system-wide | 8192 (`FILE_MAX`) |
| path / name | 1024 / 255 bytes |
| symlinks per resolution | 40 |
| mounts | 8 (`VFS_MAX_MOUNTS`) |
| pipe buffer / atomic write | 16 KiB / 4096 bytes |
| terminal line / read queue | 4095 characters + newline / 4096 bytes, 256 queued lines |
| one read()/write() | 0x7ffff000 bytes (Linux's cap), moved in 64 KiB chunks |
| readv/writev | 1024 iovecs |
| /dev/zero, /dev/random per read | 1 MiB |

## 12. Testing

One command runs everything: `kernel/tests/io/run_tests.sh [BUILD_DIR]`
(default `/tmp/io-build`):

1. Host unit tests with ASan/UBSan (`kernel/tests/io/host/`): `test_ldisc` (48 checks:
   editing keys, echo strings, signals, EOF records, VLNEXT, mode switches, overflow) and
   `test_bb` (26 checks, with pthreads as processes: an 8 MiB stream, 6 writers x 3000
   atomic records, EOF/EPIPE wake-ups, EINTR).
2. A kernel built with `init=/bin/t_io` and a K36FS image with the test programs
   (`t_io`, `t_echo`, `t_upper`, `t_stress`: freestanding, raw `syscall`; `m_stdio`,
   `m_dirent`, `m_termios`: static musl).
3. Boot 1 driven by `run_io_tests.py` over the serial socket and the QEMU monitor:
   ~375 PASS lines - every system call with its error cases, offsets shared across fork,
   dup2 redirection, FD_CLOEXEC across exec, pipes (EOF, EPIPE and death by SIGPIPE, a
   1 MiB transfer between processes with a per-byte check, 8 writers' atomic records,
   O_NONBLOCK, capacity), a shell-style `t_echo | t_upper` pipeline with fork/pipe/dup2/
   exec, getdents64 over 600 entries with a small buffer, unlink-while-open (blocks freed at
   the last close), /dev nodes, poll (timeouts, wake-ups, POLLHUP, POLLNVAL), terminal
   ioctls, canonical and raw terminal input typed over serial AND on the PS/2 keyboard
   (erase, kill, word erase, ^V, ^D EOF, partial-line EOF, VMIN/VTIME, poll, FIONREAD,
   ^C delivering SIGINT to the foreground group only, ^\ SIGQUIT, ISIG off), the musl
   programs, 3000 fork/open/pipe/dup/exit cycles with the open-description count and free
   memory back to the baseline, ~9000 fuzzed calls, umount/mount of the root.
4. `fsck.k36fs` clean; boot 2 checks a file written in boot 1; fsck clean again.

`kernel/tests/io/e2e_shell.py BUILD_DIR` drives the userland shell (`init=/bin/sh`):
pipelines, redirection, `cat` on the terminal with ^C and ^D, history with the Up arrow,
commands typed on the PS/2 keyboard, and the full-screen editor `kilo` (raw mode, arrows,
save) typed on the keyboard with a framebuffer screendump. Against the finished userland
(`/sbin/init` -> `sh`) it passes 13/13; `ps`, `lsblk`, `df`, `free`, `lspci`, `pipetest`
and the `kinfo_memmap` reproducer work too.

`kernel/tests/vt/run.sh [BUILD_DIR]` tests the virtual consoles: host unit tests of the
screen emulator (`test_vtemu`) and the switch keys (`test_vtkeys`), then the normal image
booted twice, with the PS/2 keyboard and with a USB keyboard and no PS/2 controller
(`-machine q35,i8042=off`, UTM's default), driven over the serial line (tty1), QEMU's
`sendkey` and `screendump` (`screen.py` reads the text back by matching the console font):
every switch key form, chvt, logins on two consoles, `ps`/`tty` naming them, output to a
console that is not shown, Ctrl+C / Ctrl+\ / Ctrl+D on the active console only, vi and top
surviving a switch, `narrate -S -p` on tty2 stepping a program on tty1, logout/respawn.

A longer fuzz campaign (seeds 1000-1159, 1000 calls each, run from the userland shell with
Ctrl+C for rounds that block on their own pipes) completed 73,350 calls without a panic,
and fsck was clean afterwards.

## 13. Not done, not verified

* Four virtual consoles, no pseudo-terminals; `setsid()` does not drop the controlling
  terminal (init's children get theirs from `TIOCSCTTY`); no job-control stops
  (SIGTSTP/SIGTTIN/SIGTTOU), no `TOSTOP`, no IXON flow control, no hang-up (SIGHUP) when a
  console's last description closes. The consoles' screens have no scroll region, no
  alternate screen and no scroll-back. The VirtualBox setup in docs/BUILDING.md and the
  switch keys from a real Mac keyboard in UTM were not tried (QEMU with the same virtual
  hardware was).
* Mounting a K36FS volume on a directory other than `/` is implemented (same code path as
  devfs on `/dev`) but was not tested with a second K36FS disk.
* Permissions: see docs/security.md (section 11, limitations).
* /dev/random is not a CSPRNG.
* No named pipes, no sockets, no `select` (poll only), no `sendfile`/`splice`, no file
  locks, no `mmap` of files (the process core's mmap is anonymous).
* poll wakes every poller on any change (no per-file wait lists).
* The terminal's echo and `write()` run with interrupts disabled for at most 256 bytes at
  a time; a very slow framebuffer would show up as interrupt latency.
* Real hardware: only QEMU was used. The serial RX interrupt (IRQ4) and the timer-tick
  polling fallback are written for the laptop (no UART there: the terminal then uses the
  keyboard only), but untested on it.
