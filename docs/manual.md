# The kern36 manual (for instructors)

`user/man/` holds one manual page for every program and interface of kern36: the
commands in `/bin` and `/sbin`, the system call interface and the kern36 extension calls,
the configuration files, and overview pages. Pages are plain ASCII, already laid out
(78 columns, no markup); the `man-pages` package installs them as
`/usr/share/man/man<S>/<name>.<S>` and `man(1)` shows them. This file lists the pages,
says how they were checked, and what is deliberately left out.

Pages for programs added in the November 2026 round (`strace`, `ktrace`, `dmesg`, `top`,
`ldd`, `file`, `readelf`, `less`, `time`, `man`) and for `lspci` are written by the agents
that own those programs and are not listed here.

## Conventions

- Format (shared with the other page authors): first line `NAME(S)`, `kern36 manual`
  centred, `NAME(S)` at column 78; headings in upper case at column 1, in the order NAME,
  SYNOPSIS, DESCRIPTION, OPTIONS, EXAMPLES, EXIT STATUS, FILES, DIFFERENCES FROM LINUX,
  SEE ALSO (empty ones omitted); body text indented 7 columns, option descriptions at
  column 14; subsection titles inside DESCRIPTION are indented 7 columns.
- Every statement describes kern36's own program, written from its source. Nothing is
  copied from Linux or POSIX pages. Options a program does not implement are not
  documented; options it accepts and ignores are listed as such.
- DIFFERENCES FROM LINUX says what a user of GNU/Linux would look for and not find.
- EXAMPLES are commands that were run, with their real output. Where output is wider than
  the page, the page either pipes it through `cut` (and says so in the command), or splits
  the line and says "(Long lines are split here.)". Tabs in output are shown as spaces.
  Console messages of the kernel that appear in the middle of a command's output (for
  example sudo's and useradd's log lines, which go to `/dev/kmsg`) are kept and explained.
- Readers are students who know basic C and a little of the Linux command line; the
  overview pages point to OSTEP chapters where that helps.
- Aliases (`halt`, `poweroff`) are one-line pages pointing to the real page.
- Lab pages (`bits`, `pipe`, `tsh`, `getprocname`, `syscount`, `uptime_ms`, `vtop`, `ptdump`,
  `lab5test`, `lab5fault`, `lab6test`, `lab6pipe`, and the system calls
  `k36_uptime_ms`, `k36_getprocname`, `k36_syscount`) describe only what the handouts in
  `labs/lab*/handout.md` already tell students: the interface and the required behaviour,
  never how to implement it. Where a lab program is a skeleton in the student tree, its
  page says so and describes the finished program as the handout specifies it.

## How the pages were verified

- Each page was written from the program's source in `user/bin`, `user/sbin`, `user/sh`,
  `user/cc`, `user/pkg` and `user/labs` (and the kernel source for system calls, the
  command line, signals and the terminal).
- Programs that work on Linux were run on the build host (the static kern36 binaries in
  `$(O)/user-root/bin`) with the documented options.
- Everything else was run inside kern36 under QEMU with `user/tools/k36serial.py`
  (logged in as root or as student): `ps`, `mount`, `lsblk`, `memmap`, `df`, `stat`, the
  account programs, `su`, `sudo`, `passwd`, `login`, `init`, `halt`/`poweroff`, the
  editors (keys typed over the serial line), the toolchain (`cc`, `as`, `ld`, `ar`, `nm`,
  `size`), `pkg` against a repository served from the host (`make packages`, then
  `python3 -m http.server 8080` in `$(O)/repo`), the network programs with an e1000 card
  on QEMU's user network, `lsusb` with QEMU's xHCI, a USB keyboard and a USB disk, `acpi`
  and `lsacpi`, the lab tools, `workload`/`schedviz`, and a boot with
  `sched=fifo init=/bin/sh net=off acpi=off usb=off pagefault=lab` in `kern36.cfg`.
- A lint script checked every page: the header line, at most 78 columns, no tabs, ASCII
  only, the `name - description` NAME line, the section order, and that every SEE ALSO
  reference exists (or is one of the pages written by the other agents).

## What is deliberately not documented

- `lab0demo`: the lab framework's example is excluded from the student tree
  (`labs/manifest.txt`), so it has no page (a page would be copied into the student tree).
- The lab system calls whose interface the handouts do not describe: `k36_vtop` (1100),
  `k36_ptdump` (1101), `k36_labtest` (1102), `k36_vmstat` (1103) and `k36_schedtrace`
  (1210). Their tools (`vtop`, `ptdump`, `lab5test`, `lab6test`, `workload`) have pages.
- Tests that the handouts do not name (hidden or extra tests of `lab5test` and
  `lab6test`, the kernel's `proctest=` and `acpitest=` options beyond their existence).
- Implementation details of the lab parts (the scheduling policies of lab 4, the page
  walk of lab 5, the bounded buffer of lab 6, journal replay of lab 7): `scheduling(7)`,
  `k36fs(7)` and the lab pages stay at the level of the handouts.
- The host tools (`mkfs.k36fs`, `fsck.k36fs`, `k36fs-debug`, `k36pkg-build`,
  `k36pkg-repo`, `user/tools/k36-cc`) are mentioned where useful but have no pages: they
  do not run on kern36.

## Pages

### Section 1: Commands (/bin)

| Page | Description |
|---|---|
| `acpi.1` | show battery, AC adapter and thermal information |
| `ar.1` | create and manage static libraries |
| `args.1` | show the argument list and environment a program receives |
| `arp.1` | show the ARP cache |
| `as.1` | the kern36 assembler |
| `basename.1` | strip the directory part and a suffix from a path name |
| `bits.1` | show 32-bit numbers in decimal, hex and binary (lab 1) |
| `cat.1` | concatenate files to standard output |
| `cc.1` | the kern36 C compiler |
| `chgrp.1` | change the group of files |
| `chmod.1` | change file permissions |
| `chown.1` | change the owner and group of files |
| `clear.1` | clear the terminal screen |
| `cmp.1` | compare two files byte by byte |
| `cp.1` | copy files and directories |
| `cpuinfo.1` | show the processor's vendor, model and some features |
| `crash.1` | make a process fail on purpose |
| `cut.1` | select fields or characters from each line |
| `date.1` | print the date and time |
| `df.1` | show free space on file systems |
| `dirname.1` | strip the last component from a path name |
| `du.1` | show the disk space used by files and directories |
| `echo.1` | print arguments |
| `edit.1` | a small line editor |
| `env.1` | run a program in a modified environment |
| `false.1` | do nothing and fail |
| `fetch.1` | download a file over HTTP |
| `find.1` | search for files in a directory tree |
| `forktest.1` | demonstrate fork(2) and wait(2) |
| `free.1` | show memory use |
| `getprocname.1` | try the k36_getprocname system call (lab 3) |
| `grep.1` | print lines that match a pattern |
| `groups.1` | print the groups a user belongs to |
| `head.1` | print the first part of files |
| `hello.1` | the smallest kern36 program |
| `hexdump.1` | show file contents in hexadecimal |
| `host.1` | look up a host name or address |
| `hostname.1` | show or set the name of the machine |
| `httpd.1` | a small static web server |
| `id.1` | print user and group IDs |
| `kill.1` | send a signal to processes |
| `kilo.1` | a small full-screen text editor |
| `lab5fault.1` | test demand-zero paging (lab 5 stretch) |
| `lab5test.1` | run the lab 5 (paging) tests inside kern36 |
| `lab6pipe.1` | test real pipes through your bounded buffer (lab 6) |
| `lab6test.1` | run the lab 6 (locks and condition variables) tests |
| `ld.1` | the kern36 static linker |
| `ln.1` | make hard or symbolic links |
| `login.1` | sign on at the console |
| `ls.1` | list directory contents |
| `lsacpi.1` | list the devices described by the ACPI firmware tables |
| `lsblk.1` | list block devices |
| `lsusb.1` | list USB controllers and devices |
| `memhog.1` | allocate and touch memory |
| `memmap.1` | show the physical memory map and memory totals |
| `mkdir.1` | make directories |
| `more.1` | page through text one screen at a time |
| `mount.1` | list mounted file systems, or mount one |
| `mv.1` | move or rename files |
| `napper.1` | an interactive-like process for scheduling experiments |
| `nc.1` | read and write network connections (netcat) |
| `netstat.1` | show network connections, interfaces and statistics |
| `nm.1` | list the symbols of object files |
| `passwd.1` | change a user's password, or lock an account |
| `ping.1` | send ICMP echo requests to a host |
| `pipe.1` | run two commands connected by a pipe (lab 2) |
| `pipetest.1` | demonstrate a pipe between two processes |
| `pkg.1` | install, upgrade and remove kern36 packages |
| `printenv.1` | print environment variables |
| `ps.1` | list processes |
| `ptdump.1` | list what a process's page tables map |
| `pwd.1` | print the current directory |
| `rm.1` | remove files and directories |
| `rmdir.1` | remove empty directories |
| `schedviz.1` | draw a scheduling trace as a text chart |
| `seq.1` | print a sequence of numbers |
| `sh.1` | the kern36 shell, a command interpreter |
| `size.1` | show the sizes of an executable's parts |
| `sleep.1` | wait for a time |
| `sort.1` | sort lines of text |
| `spin.1` | a CPU-bound process for scheduling experiments |
| `stat.1` | show the status of files |
| `su.1` | run a shell as another user |
| `sudo.1` | run a command as another user, as a policy allows |
| `sync.1` | write cached file system data to disk |
| `syscount.1` | count this program's own system calls (lab 3 stretch) |
| `tail.1` | print the last part of files |
| `tee.1` | copy standard input to standard output and to files |
| `touch.1` | change file times, or create empty files |
| `tr.1` | translate, delete or squeeze characters |
| `true.1` | do nothing and succeed |
| `tsh.1` | a tiny teaching shell (lab 2 stretch) |
| `umount.1` | unmount file systems |
| `uname.1` | print the name and version of the running kernel |
| `uniq.1` | report or remove repeated adjacent lines |
| `uptime.1` | show how long the system has been running |
| `uptime_ms.1` | print the time since boot in milliseconds (lab 3) |
| `vi.1` | a small modal text editor in the style of vi |
| `vtop.1` | show how a virtual address is translated, level by level |
| `wc.1` | count lines, words and bytes |
| `which.1` | show where a command is found along $PATH |
| `whoami.1` | print the effective user name |
| `workload.1` | run jobs and report how the scheduler ran them |
| `xargs.1` | build and run command lines from standard input |
| `yes.1` | print a line over and over |

### Section 2: System calls

| Page | Description |
|---|---|
| `k36_getprocname.2` | get the name of a process (lab 3) |
| `k36_kinfo.2` | get kernel information as text |
| `k36_netinfo.2` | get the network state as text |
| `k36_procinfo.2` | get information about one process of the system |
| `k36_syscount.2` | count the caller's system calls (lab 3 stretch) |
| `k36_uptime_ms.2` | milliseconds since the kernel started |
| `k36_watch.2` | record what a group of processes did (lab grading) |
| `syscalls.2` | the kern36 system call interface |

### Section 5: File formats and configuration files

| Page | Description |
|---|---|
| `group.5` | the group file |
| `hostname.5` | the name of the machine |
| `hosts.5` | host names known without asking DNS |
| `inittab.5` | what init starts at boot and runs at shutdown |
| `k36pkg.5` | the kern36 package file and repository index formats |
| `kern36.cfg.5` | the kernel command line file |
| `motd.5` | the message of the day |
| `passwd.5` | the user account file |
| `profile.5` | start-up files of login shells |
| `rc.5` | the boot script |
| `resolv.conf.5` | the DNS resolver's configuration |
| `shadow.5` | the password hash file |
| `sources.list.5` | where pkg finds packages |
| `sudo.conf.5` | the policy of sudo: who may run what as whom |

### Section 7: Overviews

| Page | Description |
|---|---|
| `boot.7` | what happens from power-on to the login prompt |
| `cmdline.7` | the kernel command line and kern36.cfg |
| `hier.7` | the layout of the kern36 file system |
| `intro.7` | introduction to kern36 for its users |
| `k36fs.7` | the kern36 journaling file system, from a user's view |
| `scheduling.7` | how kern36 shares the processor among processes |
| `signals.7` | signals in kern36 |
| `tty.7` | the kern36 terminal: keyboard, screen and serial console |

### Section 8: Administration commands (/sbin)

| Page | Description |
|---|---|
| `dhcp.8` | configure a network interface by DHCP |
| `groupadd.8` | create a group |
| `halt.8` | stop the system (see reboot(8)) |
| `ifconfig.8` | show or configure network interfaces |
| `init.8` | process 1: start the system and keep it running |
| `mountboot.8` | mount the EFI System Partition on /boot |
| `poweroff.8` | stop the system (see reboot(8)) |
| `reboot.8` | restart or stop the system |
| `route.8` | show or change the IPv4 routing table |
| `useradd.8` | create a user account |
| `userdel.8` | delete a user account |
| `usermod.8` | change a user account |
