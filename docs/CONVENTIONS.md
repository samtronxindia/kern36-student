# kern36 - working conventions

Target: Acer Nitro 5 (Intel CPU + Nvidia dGPU variants), x86_64, UEFI boot, no legacy BIOS.
Milestone 1: boot via our own UEFI loader, GDT/IDT, paging, heap, ACPI, APIC, timer,
framebuffer console, PS/2 keyboard, serial, PCI enumeration. Tested in QEMU + OVMF first.

## Layout and ownership
| Path | Owner | Contents |
|---|---|---|
| `include/bootinfo.h` | skeleton (frozen) | bootloader -> kernel handoff contract |
| `boot/` | bootloader | UEFI application, own `Makefile`, own EFI headers (no gnu-efi/EDK2) |
| `kernel/arch/x86_64/`, `kernel/mm/`, `kernel/acpi/` | kernel core | CPU tables, interrupts, APIC, timer, memory, ACPI |
| `kernel/drivers/` | drivers | serial, framebuffer console, PS/2 keyboard, PCI |
| `kernel/lib/`, `kernel/main.c`, `kernel/stubs.c`, `Makefile`, `kernel/linker.ld` | skeleton | shared; do not edit, report needed changes instead |
| `kernel/include/kernel/*.h` | see header comment | the interfaces; signatures are frozen, additions are fine in headers you own |
| `docs/<area>.md` | each owner | short design notes + anything real-hardware specific |

Only write inside paths you own. Do not run `git` commands that write (the integrator commits).

## Build
- `make O=/tmp/<yourname>-build` - ALWAYS use a private `O=` directory; others build concurrently.
- `make kernel O=...` compiles and links only the kernel. `make run-headless O=...` boots QEMU
  with no display: serial goes to `$(O)/serial.log`, debugcon to `$(O)/debugcon.log`, QEMU
  monitor on `$(O)/monitor.sock` (use `socat - UNIX-CONNECT:...` or python to send
  `screendump /tmp/x.ppm`, `sendkey a`, `quit`). Wrap in `timeout`.
- Kernel C: gcc, `-ffreestanding -mno-red-zone -mcmodel=kernel -mgeneral-regs-only`, no libc,
  no floating point. Assembly: GAS `.S` files (AT&T syntax, preprocessed by gcc).
- Every `.c`/`.S` under `kernel/` is picked up automatically.
- Code must build with zero warnings under `-Wall -Wextra`.

## Code style
- C11 (gnu11), 4-space indent, `snake_case`, `<stdint.h>` fixed-width types, `static` by default.
- Log with `kprintf("subsys: message\n")`; fatal errors use `panic()`.
- Comment the *why* and every hardware quirk, with the spec section (Intel SDM, ACPI, UEFI, PCI).
- No dynamic allocation before `heap_init()`; the console and serial drivers run before the
  memory manager exists.
- Real hardware differs from QEMU: no COM1 UART on the laptop, the keyboard goes through the
  EC's i8042 emulation, x2APIC may be force-enabled by firmware, framebuffer is typically
  1920x1080 BGRX with pitch possibly != width*4. Never assume a device exists; probe and log.

## Milestone 2: storage and K36FS (journaling filesystem, our own on-disk format)
| Path | Owner | Contents |
|---|---|---|
| `kernel/include/kernel/block.h` (frozen), `kernel/block/`, `kernel/drivers/ahci.c`, `kernel/drivers/nvme.c`, `docs/storage.md` | storage | block layer, GPT, ramdisk, AHCI, NVMe |
| `fs/k36fs/` (`k36fs.h` API frozen), `docs/k36fs.md` | k36fs | portable FS library + journal, host tools in `fs/k36fs/tools/`, tests |
| `kernel/fs/`, `kernel/include/kernel/vfs.h`, `kernel/shell.c`, `docs/vfs.md` | vfs | glue from block layer to the library, paths, open files, shell file commands |
| `Makefile`, `kernel/main.c`, `kernel/stubs.c`, `rootfs/` | integrator | shared; report needed changes |

- `make fsimage O=...` builds the host tools and a K36FS image from `rootfs/`; once
  `$(O)/k36fs.img` exists, `make run-headless` attaches it as a second disk (AHCI by default,
  `DISK_BUS=nvme` for NVMe). At milestone 2 the kernel had no threads or scheduler: all I/O
  is synchronous (disk I/O still is: polled).
- The kernel build compiles `fs/k36fs/*.c` with `-DKFS_KERNEL` (and `-mgeneral-regs-only`:
  no floating point anywhere in the library).

## Milestone 3: userspace
Goal: protected user processes running real programs from the K36FS root: `init`, a shell
with pipes and redirection, and the usual utilities, on a Linux-compatible system call ABI
(see `kernel/include/kernel/syscall_list.h`). Later milestones add users/permissions and turn
parts of this code into student labs, so keep policies in small, well-named, self-contained
files (the scheduling policy, the page-table walk, the pipe buffer, the system call table).

| Path | Owner | Contents |
|---|---|---|
| `kernel/arch/x86_64/`, `kernel/mm/`, `kernel/proc/`, `kernel/sched/`, `kernel/syscall/sys_*.c`, `docs/process.md` | process core | user mode, address spaces, syscall entry, ELF exec, fork/exit/wait, scheduler, sleep/wake, signals, time |
| `kernel/fs/`, `kernel/ipc/`, `kernel/tty/`, `kernel/dev/`, `kernel/drivers/{ps2kbd,serial,console}.c`, `kernel/shell*.c`, `docs/io.md` | I/O | per-process descriptors, file system calls, pipes, tty line discipline, /dev, kernel shell upkeep |
| `user/`, `rootfs/`, `docs/userland.md` | userland | C library, crt0, init, shell, utilities, their build |
| `kernel/include/kernel/{proc,sched,uaccess,fdtable,syscall,syscall_list}.h` (frozen), `kernel/syscall/table.c`, `kernel/main.c`, `kernel/stubs.c`, `Makefile` | integrator | contracts between the three |

- `make user O=...` builds user programs; `make fsimage O=...` stages `rootfs/` +
  `$(O)/user-root/` + `$(ROOTFS_EXTRA)` into the K36FS image. `CMDLINE="init=/bin/x"` sets
  the kernel command line. Kernel-side tests may keep their own tiny test programs (built
  with the host gcc, `-static -nostdlib`, or with `musl-gcc -static`, which is installed) in
  a directory they own and add them with `ROOTFS_EXTRA=`.
- User programs: static, non-PIE ELF64 `ET_EXEC`, linked at 0x400000, System V AMD64 ABI,
  Linux process start-up stack (argc, argv, envp, auxv with AT_PAGESZ, AT_RANDOM, AT_NULL).

## Milestone 4: users and privilege
All permission decisions go through `kernel/fs/perm.c` (`<kernel/perm.h>`); credentials and
the set*id calls are in `kernel/proc/cred.c`. Design and rules: `docs/security.md`.

| Path | Owner | Contents |
|---|---|---|
| `kernel/proc/cred.c`, `kernel/fs/perm.c`, `kernel/include/kernel/perm.h`, `docs/security.md` | users | credentials, permission checks, the student-level description |
| `user/bin/{login,su,passwd,sudo,groups,chown,chgrp}.c`, `user/sbin/{useradd,userdel,groupadd,usermod}.c`, `user/lib/{acct,owner}.[ch]`, `user/libc/{sha256,crypt}.c`, `user/tests/perm/` | users | account programs, password hashing, tests |
| `rootfs/etc/{passwd,group,shadow,sudo.conf}`, `rootfs/.k36fs-owners`, `rootfs/usr/share/doc/sudo.txt` | users | default accounts, policy, image ownership map |

Contract additions (additions only, nothing changed): `struct cred` gained `suid`, `sgid`,
`ngroups`, `groups[16]` (after the original four fields); `syscall_list.h` gained 113-120
(setreuid ... getresgid), 164 settimeofday, 227 clock_settime, 260 fchownat; `vfs_fs_ops`
gained optional `set_creds`, `chown`, `utimens`; `k36fs.h` gained `kfs_set_creds`, `kfs_chown`,
`kfs_utimens`; `struct chrdev_info` gained `gid`. The default image boots to `/bin/login`
(root/root, student/student); `user/tools/k36serial.py` logs in automatically.

## Milestone 5: compiler, packages, networking (three engineers in parallel)
Rules for everyone:
- ALWAYS build and test in a private directory (`make O=/tmp/<you>-build`); never in `build/`.
  Remove large scratch directories when you finish; the disk is shared and not large.
- Never run git commands that write. Never remove or alter lab markers (`//LABn:...`), files
  under `labs/`, or `prebuilt` manifest entries; the student tree must keep building
  (`make student-check` must pass, and `make selfcheck O=... LABS=1,3` is a quick end-to-end
  check you can run once at the end).
- If a file outside your work fails to compile because someone is mid-edit, `sleep 60` and retry.
- The system call ABI is Linux x86_64: new calls take their Linux numbers and structure
  layouts (append to `kernel/include/kernel/syscall_list.h`, keeping it sorted), so a static
  binary built with our C library also runs on the Linux build host. Use that: develop and test
  user programs on the host first, then on kern36 in QEMU.
- The image boots to a login prompt (root/root, student/student). `user/tools/k36serial.py`
  boots QEMU and types into the shell over serial, logging in as root automatically; tests that
  need their own PID 1 use `CMDLINE="init=..."`.
- Regression suites that must still pass when you finish (run the ones your change can touch):
  `kernel/tests/proc/run.sh rr`, `kernel/tests/io/run_tests.sh /tmp/<you>-io`,
  `user/tests/perm/run.sh /tmp/<you>-perm`, `make fstest O=... TEST_LEVEL=quick`, and the
  userland suites in docs/userland.md.
- Zero warnings under -Wall -Wextra. Document your part in docs/ for an OS student.

| Area | Owner | Paths |
|---|---|---|
| C compiler | compiler | `user/cc/`, `user/tests/cc/`, `docs/compiler.md`, install rules for `/usr/include`, `/usr/lib` |
| Packages | packages | `user/pkg/`, `tools/pkg/`, `rootfs/etc/pkg/`, `docs/packages.md`, `kernel/fs/fat/` (boot-partition driver) |
| Networking | network | `kernel/net/`, `kernel/drivers/net/`, socket system calls, `user/libc` socket/resolver code, `user/bin` network tools, `docs/network.md` |
| ACPI (ACPICA import) | acpi | `third_party/acpica/` (imported, unmodified upstream sources + licence), `kernel/acpi/` (OS services layer, glue, EC, power, battery), `docs/acpi.md` |
| USB | usb | `kernel/drivers/usb/` (xHCI, hub, HID, mass storage), `docs/usb.md` |

Imported third-party code lives only under `third_party/<name>/` with its licence file and a
`README.kern36` stating the upstream URL, version/commit and every local change. Everything
else in the tree is original.
