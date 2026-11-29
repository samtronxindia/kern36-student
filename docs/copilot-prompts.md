# Ready-to-paste prompts for an AI coding assistant

Paste the common block first, then one task. One task per chat and per branch.

## Common block (paste before every task)

```
You are working in the kern36 repository, a from-scratch x86_64 teaching operating system.
Before writing any code, read .github/copilot-instructions.md and the docs/ file for the
subsystem you will touch, then tell me your plan in a few lines.

Rules:
- Create and work on a new git branch for this task. Do not touch files outside the paths
  the task names.
- Build only with a private build directory: make -j4 O=/tmp/k36 && make fsimage O=/tmp/k36
- Zero compiler warnings. Add a test for what you build.
- Never remove or edit //LABn: markers, anything under labs/*/hidden, or third_party/.
- When you finish, run the tests from copilot-instructions.md that your change can affect and
  tell me exactly which you ran, which passed, and which you did not run.
- If something needs a design decision, stop and ask me.
```

## Task 1: build on Apple Silicon Macs

```
Task: make kern36 build on a non-x86 host (Apple Silicon macOS and arm64 Linux).
Today the Makefiles assume the host gcc produces x86_64 code. Add a CROSS prefix (for example
CROSS=x86_64-linux-gnu- or x86_64-elf-) used for the kernel, bootloader-independent parts and
all user programs, detected automatically when `uname -m` is not x86_64; keep the host
compiler for host tools (fs/k36fs/tools, tools/pkg, labs/tools). The bootloader already uses
clang with an explicit target. Tests that run kern36 user programs natively on the host must
be skipped with a clear message on non-x86 hosts, not fail.
Paths: Makefile, user/Makefile, boot/Makefile, labs/labs.mk, kernel/net/net.mk,
tools/pkg/pkg.mk, fs/k36fs/tools/Makefile, Dockerfile, docs/BUILDING.md.
Done when: on x86_64 Linux the build output is byte-identical to before (compare kernel.elf),
and docs/BUILDING.md has exact, tested-as-far-as-you-can steps for macOS with Homebrew.
```

## Task 2: less

```
Task: write user/bin/less.c, a pager: forward and backward by line, page and half page
(j k space b d u, arrows, PgUp/PgDn), g/G, /search with n and N, q to quit, line numbers
with -N, reading a file argument or standard input (when stdin is a pipe, read keys from
/dev/tty). Use raw terminal mode exactly the way user/bin/vi.c does (including its handling
of a lone Esc). Handle long lines by wrapping, tabs, and window size from TIOCGWINSZ.
Paths: user/bin/less.c, tools/pkg/manifest (add /bin/less to the coreutils or editors
stanza), rootfs/usr/share/doc/commands.txt, docs/userland.md.
Test: a script that drives it through a pty on the host (the binary runs natively on Linux),
like the vi test described in the commit that added vi.
```

## Task 3: tar and gzip

```
Task: write user/bin/tar.c (create, extract and list ustar archives: -c -x -t -f -v -C, files,
directories, symlinks, modes, owners, mtimes, long names via the ustar prefix field) and
user/bin/gzip.c with gunzip and zcat behaviour (DEFLATE written from scratch: a correct
decoder for all block types, and an encoder that may use fixed Huffman codes or stored blocks
first; CRC-32; -d -c -k -1..-9 accepted). No code copied from zlib or other projects.
Paths: user/bin/tar.c, user/bin/gzip.c, tools/pkg/manifest, docs/userland.md,
rootfs/usr/share/doc/commands.txt, user/tests/util/ (new test scripts).
Test on the host against GNU tar and gzip in both directions (ours creates, theirs extracts,
and the reverse) on generated trees and files including empty, 1-byte, incompressible and
multi-megabyte inputs; then run the same script inside kern36.
```

## Task 4: boot the previous kernel when a new one fails

```
Task: after `pkg upgrade` installs a new kernel, /boot holds kernel.elf and kernel.old, but
the bootloader always loads kernel.elf. Add a fallback: the loader keeps a small boot-attempt
counter (a file on the EFI System Partition or a UEFI variable; choose and justify), the
kernel clears it once init has started successfully (a small call from user/sbin/init.c or
/etc/rc through an existing mechanism), and when the counter shows two failed attempts the
loader boots kernel.old and says so on screen. Holding a key during boot must also offer the
old kernel. Read docs/boot.md and docs/packages.md section 6 first.
Paths: boot/, kernel/fs/fat/ only if a write helper is needed, user/sbin/init.c or
rootfs/etc/rc, docs/boot.md, docs/packages.md.
Test in QEMU: install a deliberately broken kernel.elf (for example one that panics at
start), reboot, and show the system comes up on kernel.old after two attempts.
```

## Task 5: sudo kmon

```
Task: add a root-only way to enter the kernel-mode shell (kernel/shell.c, which today only
runs as a fallback when no init exists) from a running system and return: a kern36 extension
system call in the 1300-1349 range that suspends normal scheduling, runs the kernel shell on
the console until the user types `exit`, then resumes; plus user/bin/kmon.c which calls it
(so `sudo kmon`). Only euid 0 may call it. Read the concurrency model in
kernel/include/kernel/proc.h and docs/io.md (the tty) first: the kernel shell reads the
keyboard and serial port directly, so the tty must be detached and re-attached cleanly.
Paths: kernel/shell.c, kernel/syscall/ (new file), kernel/include/kernel/syscall_list.h,
user/bin/kmon.c, user/include, user/libc (wrapper), tools/pkg/manifest, docs/process.md.
Test: scripted session with user/tools/k36serial.py: log in as student, `kmon` is refused,
`sudo kmon` enters, run `mem` and `lspci`, `exit`, then a normal shell pipeline still works
and background processes started before kmon are still alive.
```

## Task 6: TCP window scaling

```
Task: implement the TCP window scale option (RFC 7323 section 2) in kernel/net/tcp.c: offer
it on SYN, accept it on SYN-ACK only if we offered, apply the shift to received and
advertised windows after the handshake, and raise the default receive buffer so more than
64 KiB can be in flight. Do not add timestamps or SACK. Read docs/network.md first.
Paths: kernel/net/tcp.c, kernel/net/net_internal.h, kernel/tests/net/ (new peer tests),
docs/network.md.
Test: kernel/tests/net/peer_tests.py and run_net_tests.py must still pass in all three
interrupt modes; add peer tests for scaling negotiated, scaling refused by the peer, and a
transfer that needs a window above 64 KiB; report throughput before and after.
```

## Task 7: virtio network card

```
Task: write a virtio-net driver (modern virtio 1.x over PCI, device 1af4:1041, and the
transitional 1af4:1000 if cheap) in kernel/drivers/net/virtio_net.c, registering a netif the
same way kernel/drivers/net/e1000.c does: feature negotiation (MAC, status; no offloads, no
mergeable buffers unless required), split virtqueues for RX and TX with DMA buffers, MSI-X
interrupts via irq_alloc_vector with polling from the tick hook as fallback, link status.
Paths: kernel/drivers/net/virtio_net.c, kernel/drivers/net/probe.c, kernel/net/net.mk (a
NIC=virtio switch), kernel/tests/net/run_net_tests.py (a virtio boot), docs/network.md.
Test: the existing network suites with NIC=virtio, plus fetch of a 16 MiB file with a
SHA-256 comparison.
```
