# Building and running kern36

kern36 builds on Linux with gcc, clang/lld (for the UEFI loader), GNU make, Python 3 and
mtools, and runs in QEMU with the OVMF UEFI firmware. Ubuntu 24.04 is the reference
system. **For the course projects use Ubuntu 24.04 and nothing else:** on Windows through
WSL2 (section 2), on a Mac in a UTM virtual machine (section 3.0). The student tree does not
build natively on macOS. The whole build takes about a minute; the tree with a build needs
about 1 GB of disk.

kern36 is an x86-64 system: on a host whose own CPU is not x86-64 (Apple Silicon macOS,
an arm64 Linux machine) the Makefiles need a *cross* compiler that targets x86-64 instead
of the host's native one. They detect this automatically from `uname -m` and set `CROSS`,
a GNU target-triple prefix (`CC=$(CROSS)gcc`, `AR=$(CROSS)ar`, ...): empty (plain `gcc`)
on an x86-64 host, `x86_64-linux-gnu-` elsewhere (the Debian/Ubuntu arm64 package name,
section 1), `x86_64-elf-` on macOS. Pass `CROSS=` explicitly for a different toolchain, e.g. `CROSS=x86_64-elf-`
for the Homebrew tap used on macOS (section 3). The UEFI loader (`boot/`) already
cross-compiles unconditionally with clang's `--target=`, and host tools (K36FS, the
package tools, the project grader) always use the host's own compiler, since they run on the
build machine itself, not inside kern36: `CROSS` does not apply to them. A handful of host
tests execute kern36's own x86-64 binaries directly (`make -C user test`, `user/tests/cc/
host.sh`): they print `SKIP: ...` and exit 0 on a non-x86-64 host instead of failing,
since there is nothing to run them with short of an emulator.

Contents: 1 Ubuntu 24.04 - 2 Windows 11 (WSL2) - 3 macOS (3.0 Ubuntu in UTM, for the course) - 4 the container - 5 make
targets - 6 running the disk image (QEMU, UTM, real hardware; 6.1 updating kern36, the release image) - 7 debugging with gdb -
8 troubleshooting.

## 1. Ubuntu 24.04 (native)

```sh
sudo apt update
sudo apt install -y build-essential clang lld llvm python3 qemu-system-x86 ovmf \
                    mtools gdisk dosfstools musl-tools gdb git pandoc
# x86-64 Ubuntu: the native compiler is enough.
sudo apt install -y gcc binutils
# arm64 Ubuntu (Raspberry Pi, an ARM server, ...): a cross compiler targeting x86-64
# instead; the Makefiles pick it up on their own (CROSS=x86_64-linux-gnu-, see above).
sudo apt install -y gcc-x86-64-linux-gnu binutils-x86-64-linux-gnu
# get the tree (once); later fixes arrive with: git pull --no-rebase --no-edit
git clone https://github.com/samtronxindia/kern36-student.git kern36 && cd kern36
make -j"$(nproc)"        # kernel, UEFI loader, boot disk          -> build/
make fsimage             # C library, shell, programs, root disk  -> build/k36fs.img
make run                 # QEMU window; the serial console is in this terminal
```
kern36 boots in a few seconds and asks for a login (user `student`; your instructor gives
the password, see also `docs/security.md`). Log out with `exit`; stop the machine with
`halt` (as root) or by closing the QEMU window.

Project work: `make grade PROJECT=1` builds whatever changed, boots kern36 in QEMU without a
window and grades the project (about 20 s). Your own project programs (`user/labs/*.c`) are put
into `/bin` by `make fsimage`. `make run` runs `make fsimage` for you when a user program
or rootfs file is newer than the disk image (this resets files created on the root disk
inside kern36; packages installed there with `sudo pkg install` are put back and stay
installed; `FSAUTO=0` turns the automatic rebuild off).

`make run`, `make run-term` and `make debug` also attach a home disk, `home.img` in the source
folder, which kern36 mounts on `/home` (`man mounthome` inside kern36). It is made once and
never rebuilt, so what users keep in their home directories survives rebuilds and
`make clean`. `HOME_DISK=0` runs without it; delete `home.img` to start with an empty one.
Tests and `make grade` never use it.

Several build directories can coexist: every target takes `O=dir` (default `build`).
On an arm64 host QEMU still emulates the x86-64 CPU entirely in software (TCG, no
hardware acceleration for a foreign architecture): expect `make run`/`make grade` to be
noticeably slower than compiling, which runs at full native speed with the cross compiler.

## 2. Windows 11 with WSL2 (for example the Lenovo Legion)

1. Enable virtualization in the firmware setup if it is off (Lenovo: F2 at power-on,
   *Configuration* -> *Intel Virtual Technology* / *AMD SVM* -> Enabled). Task Manager ->
   Performance -> CPU shows "Virtualization: Enabled" when it is on.
2. In PowerShell as administrator: `wsl --install -d Ubuntu-24.04`, reboot, open
   "Ubuntu 24.04" from the Start menu, choose a user name and password.
3. In the Ubuntu window, follow section 1 exactly. Keep the tree in the Linux file system
   (`~/kern36`), not under `/mnt/c/...`: building there is 10x slower.
4. `make run` opens the QEMU window through WSLg (Windows 11 has it built in). If no
   window appears, use `make run-term` (the console in the terminal) and run
   `wsl --update` in PowerShell.
5. To edit with Visual Studio Code on Windows: install the "WSL" extension, then
   `code .` in the Ubuntu terminal.

## 3. macOS (Apple Silicon and Intel)

kern36 is an x86-64 system built with GNU/Linux tools. For the course projects, run Ubuntu
24.04 in a virtual machine (section 3.0). Sections 3.1 (Homebrew, native) and 3.2 (Docker) are
other ways to build the complete kern36 source; the student tree is not supported there
(3.1 cannot link its prebuilt objects at all). Whichever way, QEMU still emulates the x86-64
CPU to *run* kern36 (unavoidable: the Mac's own CPU, Intel or Apple Silicon, is never the one
the kernel boots on).

### 3.0 For the course projects: Ubuntu 24.04 in UTM

1. Install UTM (mac.getutm.app, free).
2. Download Ubuntu 24.04 LTS from ubuntu.com: the **ARM64** image on an Apple Silicon Mac
   (M1 and later), the **AMD64** image on an Intel Mac. The desktop edition gives you a QEMU
   window for kern36; the server edition works too, with `make run-term`.
3. In UTM: *Create a New Virtual Machine* -> **Virtualize** (not Emulate) -> *Linux* -> choose
   the image. Give it at least 4 GB of memory, 4 CPU cores and 25 GB of disk. Install Ubuntu.
4. In Ubuntu's terminal follow section 1. On an Apple Silicon Mac that includes the line for
   arm64 Ubuntu (the cross compiler).
5. `git clone https://github.com/samtronxindia/kern36-student.git kern36 && cd kern36`, then
   `make -j4 && make fsimage && make run` (or `make run-term` without a desktop).

On an Apple Silicon Mac the kern36 inside QEMU is emulated in software, so boots and
`make grade` take a few times longer than on an x86-64 machine; the grader's time limits
have room for that.

### 3.1 Homebrew (native build, no container)

Uses the `x86_64-elf-gcc`/`x86_64-elf-binutils` Homebrew formulae (official
`homebrew-core`, with bottles for both Apple Silicon and Intel) as the cross compiler that
`CROSS` picks up (the Makefiles choose it on macOS without being told), Homebrew's `llvm`
and `lld` for clang and `lld-link` (needed for the UEFI loader; Apple's own Xcode clang
does not ship `lld-link`), and Homebrew's `make` because macOS ships GNU make 3.81, which is
too old. `make`, `make fsimage` and `make run` were run this way on an Apple Silicon
MacBook Air in November 2026, through login, compiling a C program inside kern36, and
`sudo poweroff`. `make grade` and an Intel Mac have not been tried yet - if a step does not
match what you see, please report it.

```sh
xcode-select --install                     # git and the basic command-line tools, if missing
brew install x86_64-elf-gcc llvm lld make qemu mtools python3 gptfdisk pandoc git
export PATH="$(brew --prefix llvm)/bin:$PATH"     # clang + lld-link (llvm is keg-only)
export PATH="$(brew --prefix make)/libexec/gnubin:$PATH"   # GNU make 4 (macOS ships 3.81, too old)

git clone <course repository URL> kern36 && cd kern36
make -j"$(sysctl -n hw.ncpu)" O=/tmp/k36          # kernel, UEFI loader, boot disk
make fsimage O=/tmp/k36                           # C library, shell, programs, root disk
make run-term O=/tmp/k36                          # console in this terminal (Ctrl+A X quits)
```
`make grade PROJECT=n O=/tmp/k36` works the same way. Put the `export` lines in your shell's
rc file (`~/.zshrc` on a stock macOS) so new terminals keep them.

The instructor regression suites under `kernel/tests/proc` and `kernel/tests/io` also build
a few programs against musl libc. On a host that is not x86-64 they need an x86-64 musl
cross-compiler, by default one named `x86_64-linux-musl-gcc` (`MUSLCC=<name>` selects
another); without it those suites stop with a message saying so. Students do not need this:
`make`, `make fsimage`, `make run` and `make grade` never use musl.

Known rough edges on this path (not confirmed on real hardware): `gdb` on macOS
needs to be code-signed to attach to a process (see "Debugging" below) - not needed for
`make debug`'s remote `gdb` session over the network, only if you try to run `gdb` on a
*host* process; `dosfstools`/`mkfs.vfat` (used only by `tools/mkdisk.sh`/`mkusb.sh` for a
real-hardware USB image, not by `make fsimage`) has no direct Homebrew formula - use a
Linux machine or the container (section 3.2) for that step if you need it.

### 3.2 Docker Desktop (the course container)

1. Install Docker Desktop (docker.com). On Apple Silicon enable *Settings -> General ->
   Use Rosetta for x86_64/amd64 emulation*.
2. `git clone https://github.com/samtronxindia/kern36-student.git kern36 && cd kern36 && labs/tools/k36-shell`
   (the first time it builds the image: about 5 minutes on Intel, 10-15 on Apple
   Silicon). You get a Linux shell in `/kern36` = your kern36 directory.
3. In that shell: `make -j4 && make fsimage && make run-term`. There is no window inside
   the container: `run-term` puts the kern36 console in your terminal (`Ctrl+A` then `X`
   quits QEMU). `make grade PROJECT=n` works as everywhere.

On Apple Silicon the container runs x86-64 code under emulation and QEMU emulates the
x86-64 CPU too: expect builds and boots 2-4 times slower than on an Intel machine; the
grader's time limits have room for that. Edit the files with any Mac editor: the
directory is shared with the container.

For the course projects use a Ubuntu virtual machine instead (section 3.0). The container was
tested on x86-64 Linux only.

## 4. The container (any system with Docker)

`Dockerfile` (top of the tree) is Ubuntu 24.04 with every package needed to build and
run kern36 and the projects. `labs/tools/k36-shell` builds the image once (`kern36-dev`) and
starts a shell in it with the tree mounted at `/kern36` and your own user id, so files you
create stay yours: `labs/tools/k36-shell` (interactive) or
`labs/tools/k36-shell make grade PROJECT=2` (one command). VS Code users can instead "Reopen in
Container" (`.devcontainer/`). With `K36_DOCKER=podman` the script uses podman.

## 5. make targets

| Target | What |
|---|---|
| `make` (`all`, `image`) | kernel `build/kernel.elf`, loader `build/BOOTX64.EFI`, boot disk `build/disk.img` (64 MiB FAT, no partition table) |
| `make kernel`, `make loader` | only those |
| `make user` | C library, shell, programs -> `build/user-root/` |
| `make labprogs` | `user/labs/*.c` -> `build/labs-root/bin/` |
| `make fsimage` | root file system `build/k36fs.img` from `rootfs/` + user programs + project programs |
| `make run` | QEMU with a window, serial console on the terminal |
| `make run-term` | QEMU without a window, console in the terminal (`Ctrl+A X` quits) |
| `make run-headless` | no display at all: console to `build/serial.log` (stop it with `timeout` or `Ctrl+C`) |
| `make debug` | like run-term, stopped at the first instruction, gdb server on port 1234 (section 7) |
| `make grade PROJECT=n` | grade project n (boots QEMU headless; about 20 s) |
| `make handouts` | the project handouts as HTML in `build/handouts/` |
| `make release-image` | one bootable disk for a VM that updates itself with `pkg`, kernel included (section 6.1) -> `build/kern36-student-release.img` |
| `make hosttools`, `make fstest` | K36FS host tools (`mkfs.k36fs`, `fsck.k36fs`) and their tests |
| `make clean` | delete the build directory (never deletes `prebuilt/`) |

Variables: `O=dir` (build directory), `RELEASE_IMG=file` (where `make release-image` writes),
`CMDLINE="..."` (kernel command line, e.g.
`make run CMDLINE="sched=fifo"`; written to `\kern36.cfg` on the boot disk),
`QEMU_MEM=1G`, `DISK_BUS=nvme`, `ROOTFS_EXTRA=dir` (extra files for the root disk).
Kernel options: `init=/path` (first process), `sched=default|rr|fifo|mlfq`.

## 6. Running the disk image elsewhere

`tools/mkdisk.sh` (after `make -j4 && make fsimage`) makes ONE bootable disk image with a
GPT, the EFI System Partition (loader + kernel) and the K36FS root partition:

```sh
tools/mkdisk.sh                  # -> kern36-disk.img (256 MiB); -o FILE -s MiB to change
```

**QEMU with a window** (any OS with QEMU, e.g. `brew install qemu` on a Mac):
```sh
cp /usr/share/OVMF/OVMF_VARS_4M.fd my_vars.fd
qemu-system-x86_64 -machine q35 -m 512M \
  -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd \
  -drive if=pflash,format=raw,file=my_vars.fd \
  -drive format=raw,file=kern36-disk.img -serial stdio
```
(on macOS the firmware is `$(brew --prefix)/share/qemu/edk2-x86_64-code.fd`; use it as the
CODE drive and omit the VARS drive).

**Virtual consoles** (docs/io.md section 6, `man tty`): the screen shows one of four
consoles, tty1 ... tty4, each with its own login; the serial console (the terminal of
`make run`/`make run-term`) is tty1. In the QEMU window switch with **Alt+F1 ... Alt+F4**
or **Alt+Left / Alt+Right**; Ctrl+Alt+F1 ... F4 works too, but on a Linux desktop the
host may take it for its own consoles unless the window has grabbed the keyboard
(Ctrl+Alt+G). `chvt N` switches from any shell, also over the serial line.

**UTM** (Mac): *Create a New Virtual Machine* -> *Emulate* -> *Other* -> Architecture
**x86_64**, System **Standard PC (Q35 + ICH9)**, memory 512 MiB or more; in *QEMU*
settings keep **UEFI Boot** on; remove the default drive and *Import* `kern36-disk.img`
as the only drive (interface IDE/SATA). The keyboard works either way: without **Force PS/2
controller** (under *Input*) UTM gives the guest no PS/2 controller and a USB keyboard, which
kern36's USB HID driver handles (docs/usb.md); with it ticked, the PS/2 driver. For a serial
console add a *Serial* device (built-in terminal): it is connected to the first virtual
console, tty1.

*Virtual consoles in UTM* (docs/io.md section 6; `man tty`): kern36 has four consoles with
a login each. From a Mac keyboard, with the VM window capturing the keyboard:

| Keys on the Mac | What the guest gets | Result |
|---|---|---|
| Option+Left / Option+Right | Alt+Left / Alt+Right | previous / next console: **works without fn, use this one** |
| fn+Option+F1 ... fn+Option+F4 | Alt+F1 ... Alt+F4 | console 1 ... 4 (plain Option+F2 is a media key: brightness, ...) |
| fn+Ctrl+Option+F1 ... F4 | Ctrl+Alt+F1 ... F4 | console 1 ... 4, if macOS or UTM does not keep the combination |
| (any keyboard) `chvt 2` at a shell | - | console 2; `chvt -q` tells which one is shown |

Command is the guest's GUI key and switches nothing. If macOS is set to "Use F1, F2, etc.
keys as standard function keys", fn is not needed. These are the keys QEMU's `sendkey
alt-f2` / `alt-left` produce, and kernel/tests/vt/ checks them both with a USB-only machine
(`-machine q35,i8042=off -device qemu-xhci -device usb-kbd`, what UTM shows a guest
without Force PS/2) and with PS/2; the Mac-keyboard column itself was not tried on a real
Mac when this was written.

**VirtualBox** (Windows, Linux, Intel Macs; untested so far: what follows is derived from
the hardware kern36 drives, not from a run on real VirtualBox). VirtualBox cannot boot a raw
disk image; convert the image from `tools/mkdisk.sh` first, with either tool:
```sh
VBoxManage convertfromraw kern36-disk.img kern36.vdi --format VDI
qemu-img convert -f raw -O vdi kern36-disk.img kern36.vdi
```
Then *New*: Type **Other**, Version **Other/Unknown (64-bit)**, memory **512 MB or more**,
*Use an existing virtual hard disk file* -> `kern36.vdi`. In *Settings*: *System* ->
*Motherboard* -> **Enable EFI** (kern36 boots only under UEFI); *Storage*: the disk on a
**SATA (AHCI)** controller (kern36 has AHCI and NVMe drivers, no IDE); *Network*: adapter
type **Intel PRO/1000 MT Desktop (82540EM)** (kern36's e1000 driver); the keyboard is PS/2,
which kern36 drives. For a serial console: *Serial Ports* -> Port 1 = COM1, mode *Raw File*
(a log) or *Host Pipe*. Console switching: Alt+F1 ... Alt+F4 and Alt+Left / Alt+Right go to
the guest; Ctrl+Alt+Fn may be taken by the host (on Linux hosts VirtualBox sends it with
*Host*+F1 ...), so prefer the Alt forms or `chvt N`.

**Real hardware** (a UEFI PC such as the Acer Nitro 5 the system was written for):
disable **Secure Boot** in the firmware setup (kern36's loader is not signed), write the
image to a USB stick, and pick the stick in the firmware's boot menu (Acer: F12).
```sh
lsblk                                         # find the stick, e.g. /dev/sdb - double-check!
sudo dd if=kern36-disk.img of=/dev/sdX bs=4M conv=fsync status=progress
```
On Windows, write the image with Rufus ("DD image" mode) or balenaEtcher. Real-hardware
notes (no serial port on laptops, keyboard through the EC) are in `docs/boot.md` and
`docs/drivers.md`.

### 6.1 Updating kern36: the release image

kern36 updates itself like a Linux distribution: inside kern36, with networking (QEMU,
UTM and VirtualBox give it automatically),

```sh
sudo pkg update && sudo pkg upgrade      # then `sudo reboot` if pkg says the kernel changed
```

fetches the course's package repository (`http://pkg.samirtalegaon.com/student`, signed;
see `man pkg`, `man sources.list`). What it may change depends on the disk:

- **The disks `make run` builds** (`make fsimage`, `make grade`, `tools/mkdisk.sh`) run the
  kernel and project programs *you* compiled from your tree. pkg updates the other programs there,
  but **holds** `kernel`, `bootloader` and `lab-tools` (`/etc/pkg/hold`) and says so in one
  line: otherwise the course's stock kernel would replace your project code until your next
  rebuild. These disks are rebuilt from your tree anyway, so this is mostly not needed.
- **A release image** is for a kern36 you just use and keep up to date, in UTM, VirtualBox or
  QEMU: nothing is held, and the kernel is upgraded too (the previous one is kept as
  `/boot/kernel.old`). Get it from the course website
  (`http://pkg.samirtalegaon.com/student/images/kern36-student.img.xz`, when your
  instructor publishes it; `.sha256` next to it) and unpack it (`unxz kern36-student.img.xz`;
  on Windows 7-Zip), or build it from your tree:

  ```sh
  make -j4 && make release-image          # -> build/kern36-student-release.img (512 MiB)
  mkdir -p ~/kern36-vm && cp build/kern36-student-release.img ~/kern36-vm/kern36.img
  ```

  Keep it in a **permanent folder** such as `~/kern36-vm/` (or Documents): never in `/tmp`,
  which macOS (and many Linux systems) empty at every reboot - with your files and updates in
  it. Everything you do inside it, `pkg upgrade` included, is stored in that one file.

  Boot it like the `tools/mkdisk.sh` disk above. QEMU (keep `my_vars.fd` next to it):
  ```sh
  cd ~/kern36-vm && cp /usr/share/OVMF/OVMF_VARS_4M.fd my_vars.fd     # once
  qemu-system-x86_64 -machine q35 -m 512M \
    -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd \
    -drive if=pflash,format=raw,file=my_vars.fd \
    -drive format=raw,file=kern36.img -netdev user,id=n0 -device e1000,netdev=n0 -serial stdio
  ```
  UTM: as above, *Import* `kern36.img` as the drive (UTM copies it into its own library, in
  your home folder); keep the network device (*Shared Network*, card **Intel Gigabit Ethernet (e1000)**, docs/network.md). VirtualBox:
  convert it once (`VBoxManage convertfromraw kern36.img kern36.vdi --format VDI`) and keep the
  `.vdi` (VirtualBox updates that file, not the `.img`); network adapter **Intel PRO/1000 MT
  Desktop**, attached to NAT. Log in, change the passwords (`passwd`, `sudo passwd root`), and
  run `sudo pkg update && sudo pkg upgrade` now and then. `sudo pkg clean` frees the space the
  downloaded packages take.

## 7. Debugging the kernel with gdb

```sh
make debug                       # terminal 1: QEMU waits for gdb (console in this terminal)
gdb -x labs/tools/kern36.gdb     # terminal 2 (same directory)
(gdb) continue                   # runs to kmain (a hardware breakpoint set by the script)
(gdb) hbreak sys_k36_getprocname # stop in your system call, then run the program in kern36
(gdb) bt                         # backtrace;  p *p, info registers, next, step, finish
```
`labs/tools/kern36.gdb` loads the symbols from `build/kernel.elf` (another build
directory: `gdb -ex 'file /path/kernel.elf' -x labs/tools/kern36.gdb`), connects to
`localhost:1234` and sets a hardware breakpoint at `kmain`. The kernel runs at its link
addresses, so no relocation is needed; use `hbreak` rather than `break` for code that runs
before the kernel's own page tables are loaded. For a user program: `add-symbol-file
build/user/prog/NAME` (unstripped copies; programs are linked at 0x400000). A kernel panic
prints a register dump on the console; `addr2line -e build/kernel.elf ADDRESS` turns a RIP
into a source line. The kernel's `kprintf()` prints on the console and the serial log.

## 8. Troubleshooting

| Symptom | Fix |
|---|---|
| `qemu-system-x86_64: ... OVMF_CODE_4M.fd: No such file` | `sudo apt install ovmf` (Ubuntu 22.04 names it `OVMF_CODE.fd`: use 24.04) |
| `clang: not found` / `lld-link: not found` while building `boot/` | `sudo apt install clang lld`; on macOS `brew install llvm` and put `$(brew --prefix llvm)/bin` on `PATH` |
| `x86_64-linux-gnu-gcc: not found` (arm64 Linux) | `sudo apt install gcc-x86-64-linux-gnu binutils-x86-64-linux-gnu` |
| `x86_64-elf-gcc: not found` (macOS) | `brew install x86_64-elf-gcc` (section 3.1; on macOS the Makefiles choose `CROSS=x86_64-elf-` themselves); a non-x86_64 host with no cross compiler at all cannot build kern36 |
| `mformat: command not found` | `sudo apt install mtools` (macOS: `brew install mtools`) |
| boots to the UEFI shell (`Shell>`) | `build/disk.img` missing or stale: `make`; on real hardware: Secure Boot is still on |
| `make run` shows no window (WSL, SSH, container) | `make run-term`; for WSL `wsl --update` |
| over a serial terminal (`make run-term`) `vi` is blank or flickers, although the text is in the file | kern36 has the wrong size for the terminal window: type `resize` (needed after changing the window or font size; each login does it by itself) |
| kern36 boots but `/bin` is missing or old programs run | `make fsimage` (the root disk is only rebuilt then) |
| `make grade`: "the system stopped making progress" | your code hung the kernel (e.g. a scheduling policy lost a process); the message shows the last console lines; the full console is in `build/grade/labN/boot-*/console.log` |
| `make grade`: "the kernel panicked" | read the panic line in the message; `addr2line -e build/kernel.elf RIP` |
| very slow under WSL | the tree is under `/mnt/c`: move it to `~` |
| `Permission denied` on files after using the container | you ran docker by hand as root: `sudo chown -R $USER .`; use `labs/tools/k36-shell` |
| QEMU window grabs the mouse | `Ctrl+Alt+G` releases it |
