# kern36: instructions for AI coding assistants

kern36 is a from-scratch x86_64 operating system written in C and GNU assembly, used to teach
ECE 3600 Operating Systems (textbook: OSTEP). It boots under UEFI in QEMU (and on real PCs),
and consists of its own bootloader, kernel, journaling filesystem (K36FS), C library, shell,
about 100 user programs, a C compiler, a package manager and a TCP/IP stack. Everything is
original code except `third_party/` (ACPICA, imported unmodified).

This repository is the INSTRUCTOR tree: it contains the solutions to seven student labs,
marked with `//LABn:SOLUTION ... //LABn:STARTER ... //LABn:END` comment markers. A student
tree is generated from it. Never publish this tree where students can read it.

## Layout
| Path | Contents |
|---|---|
| `boot/` | UEFI bootloader |
| `kernel/arch/x86_64/`, `kernel/mm/`, `kernel/proc/`, `kernel/sched/` | CPU, memory, processes, scheduler |
| `kernel/fs/`, `kernel/ipc/`, `kernel/tty/`, `kernel/dev/`, `kernel/block/` | VFS, pipes, terminal, devices, block layer |
| `kernel/drivers/`, `kernel/net/`, `kernel/acpi/` | drivers, TCP/IP stack, ACPI |
| `kernel/include/kernel/` | kernel headers; `syscall_list.h` is the system call table |
| `fs/k36fs/` | the filesystem library (also built for the host), tools and tests |
| `user/libc/`, `user/include/` | the C library |
| `user/bin/`, `user/sbin/`, `user/sh/`, `user/cc/`, `user/pkg/` | programs, shell, compiler, package manager |
| `labs/` | lab handouts, tests, grader and student-tree generator |
| `docs/` | one design document per subsystem: READ the relevant one before changing code |
| `rootfs/` | files copied onto the root disk |

## Build and run (Linux x86_64; see `docs/BUILDING.md`)
```sh
make -j4 O=/tmp/k36          # kernel, bootloader, user programs (always use a private O=)
make fsimage O=/tmp/k36      # root disk image
make run-term O=/tmp/k36     # boot in QEMU, console in the terminal (Ctrl+A X quits)
python3 user/tools/k36serial.py /tmp/k36 script.txt   # scripted session over serial
```
Login: `root`/`root` or `student`/`student`.

## Rules
1. Zero warnings under `-Wall -Wextra`. C11 (gnu11), 4-space indent, `snake_case`.
2. The kernel is freestanding: no libc, no floating point (`-mgeneral-regs-only`).
3. One CPU. Kernel code is NOT preempted; it gives up the CPU only by sleeping. Interrupt
   handlers may wake sleepers but must not sleep. Read the comment at the top of
   `kernel/include/kernel/proc.h` before touching anything concurrent.
4. Never dereference a user pointer in the kernel: use `copy_from_user` / `copy_to_user`
   (`kernel/include/kernel/uaccess.h`).
5. The system call ABI is Linux x86_64 (numbers, struct layouts, errno values) for the subset
   in `syscall_list.h`; kern36 extensions use numbers >= 1000. Because of this, a user
   program built with our C library also runs on a Linux host: test user programs on the host
   first, then inside kern36.
6. A new user program is one file in `user/bin/`; it must also be listed in a `Files:` line
   of `tools/pkg/manifest`, or `make fsimage` fails.
7. Do not remove or change `//LABn:` markers, anything in `labs/*/hidden`, or
   `labs/manifest.txt` entries. After any change run `make student-check`.
8. Do not edit `third_party/`.
9. Every wait on hardware is bounded and logged; a missing device must never hang the boot.
10. Update the matching file in `docs/` when behaviour changes.

## Tests to run before calling a change done
```sh
kernel/tests/proc/run.sh rr                   # processes, scheduler, signals
kernel/tests/io/run_tests.sh /tmp/k36-io      # files, pipes, terminal
kernel/tests/vt/run.sh /tmp/k36-vt            # virtual consoles tty1..tty4 (PS/2 and USB keys)
user/tests/perm/run.sh /tmp/k36-perm          # users, permissions, sudo
make fstest O=/tmp/k36 TEST_LEVEL=quick       # filesystem and crash consistency
sh user/tests/cc/host.sh /tmp/k36             # compiler
kernel/tests/trace/run.sh /tmp/k36-trace      # tracing: strace, ktrace, dmesg
kernel/tests/observe-sched/run.sh /tmp/k36    # scheduler/process observers, pacing
kernel/tests/observe-vm/run.sh /tmp/k36       # paging and allocation observers
kernel/tests/observe-iosync/run.sh /tmp/k36   # lock, pipe, disk and journal observers
sh user/tests/man/check.sh /tmp/k36           # every program has a manual page
make selfcheck O=/tmp/k36-sc LABS=1,3         # student tree builds, labs grade 0 / 100
```
Network tests are described in `docs/network.md`, package tests in `docs/packages.md`.
Report what you ran and what you did not.

## How to work
- State the plan first, then make the smallest change that does the job.
- Add a test with every feature or fix.
- If a change needs a decision (an interface, a file format, lab difficulty), ask.
