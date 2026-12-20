# kern36: which tool answers which question

kern36 can show you what it is doing. Before guessing why a program misbehaves, pick the viewer for that kind of question and watch it happen.

Every option below was taken from the tool's own source. Companion page: `docs/map.md` (where things are in the source).

---

## 1. Six things to know first

1. **Type the full path of a demo.** Demos live in `/usr/demo`, which is not on the `PATH`. Write `lockwatch /usr/demo/thread-race -l`, not `lockwatch thread-race -l`. (`demo` lists them; `demo -i NAME` explains one; `demo NAME` just runs it.)
2. **Viewer options go before the command.** Everything after the command belongs to the command. In `lockwatch -s 300 /usr/demo/thread-race -l`, `-s 300` is lockwatch's and `-l` is the demo's.
3. **One tracing program at a time.** `strace`, `ktrace`, `narrate`, `schedwatch`, `procwatch`, `pagewatch`, `lockwatch` and `iowatch` share one kernel trace. A second one says `another program is tracing (one session at a time)`. Tools that do not use the trace can run alongside: `ps`, `top`, `pmap`, `memwatch`, `mallocwatch`, `vtop`, `ptdump`, `dmesg`, `free`.
4. **Your own programs need no root.** Watching the whole system (`-a`) does: `sudo lockwatch -a`.
5. **Fast loops lose events.** The trace holds 4096 events. A tight loop overflows it and you see `--- N events lost ---`. Use a smaller run (most demos take `-n COUNT`) or narrow what is recorded (`narrate -k`, `strace -e`).
6. **Use a second console.** kern36 has four. Press Alt+F2 (on a Mac in UTM: Option+Right), log in again, and run `ps -L`, `top -H` or a viewer with `-p PID` there while your program runs on the first. `chvt N` switches from a shell.

Tip: boot with `make run CMDLINE="net=off"` to keep the network thread `netd` (which wakes every 10 ms) out of scheduling pictures.

---

## 2. Question → tool

### System calls and the user/kernel boundary

| I want to know... | Use |
|---|---|
| Which system calls my program makes, with arguments and results | `strace CMD` (add `-f` to include children) |
| Which call fails, and with what error | `strace CMD`; failures show as `= -1 ENOENT (No such file or directory)` |
| How many of each call, and how long they took | `strace -c CMD` |
| Only certain calls | `strace -e read,write CMD` |
| Every entry into the kernel: calls, interrupts, faults, context switches | `ktrace CMD` |
| The same, as plain sentences | `narrate -k syscall CMD` |
| Whether my new system call is reached (Project 3) | `strace getprocname`. An unknown number prints as `syscall_1201(...)`; rebuild with `make fsimage` after adding it to the list so `strace` learns the name. |
| What the kernel printed (including my `kprintf` lines and "killed by SIGSEGV" lines) | `dmesg`, or `build/serial.log` on the host after `make run-headless` |

### Processes

| I want to know... | Use |
|---|---|
| What is running | `ps` (`ps -f` shows parents; `ps -l` shows state and priority) |
| fork, exec, exit and wait as they happen | `narrate -k proc CMD` |
| The process tree changing: zombies, orphans | `procwatch CMD` |
| Why a process is a zombie | `procwatch CMD`: it says `ZOMBIE ... waits for its parent to call wait` |
| What signal killed something | `echo $?` after it (128 + signal number); `narrate -k signal CMD` |
| Step through it one event at a time | add `-S` to the viewer and press `s` |

Demos: `proc-fork-wait`, `proc-exec`, `proc-zombie`, `proc-orphan`, `proc-signal`, `proc-fork-bomb-limited`.

### Scheduling

| I want to know... | Use |
|---|---|
| Who ran when, with the ready queue at each decision | `schedwatch CMD` |
| A Gantt chart with response and turnaround times | `schedwatch -b CMD` (chart and totals only) |
| The same workload under several policies | `sudo schedwatch -P fifo,rr,mlfq CMD` |
| MLFQ priority changes | `narrate -k run,prio CMD` (booted with `sched=mlfq`) |
| Which policy is active | the `sched: policy ...` line in `dmesg` |
| Measure my own policy on a made-up job mix (Project 4) | `schedviz A:100 B:10 C:10` (uses `workload`; see section 5) |

Boot with a policy: `make run CMDLINE="sched=fifo"` (or `rr`, `mlfq`).
Demos: `sched-convoy`, `sched-cpu-io`, `sched-interactive`. Helper programs: `spin`, `napper`.

### Memory

| I want to know... | Use |
|---|---|
| The regions of a running process (code, heap, stack, mappings) | `pmap PID` (`pmap -x PID` adds resident sizes; try `pmap $$`) |
| Every page fault and how the kernel resolved it | `pagewatch CMD` |
| The 4-level translation after each fault | `pagewatch -w CMD` |
| A live map of which pages are present in each region | `pagewatch -m CMD` |
| Translate one address by hand and check it (Project 5) | `vtop ADDR` (`vtop` alone shows a few of its own addresses) |
| Everything a process's page tables map | `ptdump` (`ptdump -k` adds the kernel half) |
| Why I got "Segmentation fault" | `pagewatch CMD`: it says whether there was no region at that address or the region forbids the access. Also the `killed by SIGSEGV at rip ..., addr ...` line in `dmesg`. |
| Copy-on-write after fork | `pagewatch /usr/demo/vm-cow` |
| Physical memory use over time, per process | `memwatch` |
| Totals | `free` |
| What `malloc` does on each call: splitting, coalescing, the free list | `mallocwatch CMD` |

Demos: `vm-demand-zero`, `vm-stack-growth`, `vm-mmap`, `vm-brk`, `vm-sparse`, `vm-locality`, `vm-segfault`, `vm-cow`, `alloc-coalesce`, `alloc-fragmentation`. Helper: `memhog`.

### Locks, threads and pipes

| I want to know... | Use |
|---|---|
| Who is waiting for which lock, condition variable or pipe | `lockwatch CMD` |
| Every lock take and release, not only the waits | `lockwatch -v CMD` |
| Just the totals: waits per lock, longest wait | `lockwatch -q CMD` |
| Whether I have a deadlock | `lockwatch CMD`: two "must WAIT" lines, then silence |
| Why my pipe reader never sees end of file | `lockwatch CMD`: the summary shows the reader blocked and no EOF. See `/usr/demo/sync-pipe-eof forgot`. |
| The threads of a program | `ps -L` or `top -H` on a second console |
| Thread scheduling | `narrate -k run,stop CMD`, `narrate -k thread,futex CMD` |
| Kernel mutex contention in the Project 6 tests | `sudo lockwatch -a lab6test counter` |

Demos: `thread-race`, `thread-prodcons`, `thread-sem`, `thread-deadlock` (pthreads); `sync-race`, `sync-prodcons`, `sync-pipe-eof`, `sync-deadlock` (processes and pipes).

### Disk and the file system

| I want to know... | Use |
|---|---|
| Every disk request, and whether it was sequential or a jump | `iowatch CMD` |
| The journal: log write, commit record, checkpoint | `iowatch -j CMD` |
| Disks and partitions; mounted space | `lsblk`; `df` (give a path, e.g. `df /home`) |
| What a file is | `stat FILE`, `file FILE`, `hexdump -C FILE` |
| What is in an executable | `readelf -h -l FILE` |

Demos: `io-sequential`, `io-random`, `io-fsync`.

---

## 3. The six viewers

`narrate`, `schedwatch`, `procwatch`, `pagewatch`, `lockwatch` and `iowatch` share these.

**What to watch** (give exactly one):

| Form | Meaning |
|---|---|
| `VIEWER CMD [ARG...]` | Run CMD and watch it and its children. |
| `VIEWER -p PID` | Watch a process that is already running (must be yours unless you are root). |
| `VIEWER -a` | Watch the whole system. Needs root. |

**Common options**

| Option | Meaning |
|---|---|
| `-s MS` | Slow motion: hold the system MS milliseconds after each event (1 to 10000). |
| `-S` | Step mode: hold after each event until a key. |
| `-o FILE` | Also write the output to FILE. |
| `-d SECONDS` | Stop after this many seconds. |
| `-v` | More detail. |
| `-K` | Ignore the keyboard (for scripts). |
| `-h` | Help. |

**Keys while a viewer runs**

| Key | Effect |
|---|---|
| SPACE | Pause; or, when stepping, run on. |
| `s` or ENTER | One more event. |
| `+` / `-` | Faster / slower. |
| `q` | Quit (the command is ended too). |
| Ctrl+C | Goes to the command; pacing stops at once. |

While the system is held, your program really is stopped. A hold can never hang the machine: it is released if the viewer stops answering for 10 seconds.

**Each viewer's own options**

| Viewer | Options |
|---|---|
| `narrate` | `-k KINDS` choose what to show, comma-separated: `sched` (`ready`, `run`, `stop`, `prio`), `proc` (`fork`, `exec`, `exit`, `wait`, `orphan`), `signal`, `thread`, `vm`, `sync`, `futex`, `blkio`, `fs`, `syscall`, `irq`, `timer`, `fault`, `switch`, `all`. Default: sched, proc, vm, sync, blkio, fs. `-T` no times. |
| `schedwatch` | `-b` chart and totals only. `-w COLS` chart width. `-P fifo,rr,mlfq` (root) run the command once under each policy, then restore the old one. |
| `procwatch` | `-b` event lines only, the tree once at the end. |
| `pagewatch` | `-w` translation after each fault. `-m` address-space map. `-A` physical-frame accounting. `-f` with `-p`, also follow children. With no command and no `-p` it watches the whole system (root). |
| `lockwatch` | `-q` summary only. `-a CMD` whole system until CMD ends (root). |
| `iowatch` | `-j` journal steps. `-q` summary only. `-a CMD` as lockwatch. |

`lockwatch` can name a pthread mutex (`counter_lock`) only when it starts the program itself and the program uses kern36's C library.

---

## 4. Tools with their own options

| Tool | Usage |
|---|---|
| `strace` | `strace [-f] [-c] [-o FILE] [-e NAME,...] CMD` or `... -p PID`. `-f` follow children (without it, children are not shown). `-c` summary table. Output goes to stderr unless `-o`. Strings are cut at 32 bytes. |
| `ktrace` | `ktrace [-c] [-t] [-a] [-k KINDS] [-d SECONDS] [-p PID \| CMD]`. Kinds: `syscall`, `irq`, `timer`, `fault`, `iret`, `switch`, `exit`, `all`. `-t` include timer interrupts (1000 a second). `-c` counts per second. No command and no `-p` means the whole system (root). |
| `dmesg` | `dmesg [-t]`. `-t` drops the time stamps. Holds the last 128 KiB. |
| `pmap` | `pmap [-x] [-q] PID...` |
| `vtop` | `vtop [ADDR...]`; `sudo vtop -p PID ADDR...` for another process. Addresses in hex. |
| `ptdump` | `ptdump [-k] [PID]`. Another process's PID needs root. |
| `memwatch` | `memwatch [-b] [-p] [-d MS] [-n COUNT] [-t N]`. `-b` one line per interval. `-p` per-process lines (in batch mode). `-d` interval in milliseconds (default 1000). `-t` how many processes to list. |
| `mallocwatch` | `mallocwatch [-v] [-s MS] [-S] [-w WIDTH] CMD`. `-S` waits for ENTER after each call. Only a command, no `-p`. |
| `top` | `top [-b] [-H] [-n COUNT] [-d SECONDS] [-o cpu\|mem\|pid\|time]`. Keys: `q` quit, `H` threads, `P`/`M`/`N`/`T` sort, `k` kill, `h` help. |
| `ps` | `ps`, `ps -f`, `ps -l`, `ps -u`, `ps -L` (threads). It always lists every process. |
| `time` | `time [-p] [-v] CMD`. Very short commands show 0.000 (CPU time is sampled once a millisecond). |
| `free` | `free [-b\|-k\|-m\|-g\|-h]` |
| `readelf` | `readelf [-h] [-l] [-S] [-s] [-a] FILE` |
| `demo` | `demo` (list), `demo -i NAME` (what it shows and how to watch it), `demo NAME [ARG...]` (run it). |

### The same letter, different meanings

| Letter | Watch out |
|---|---|
| `-a` | Whole system in the six viewers. In `ktrace` it means "record every kind". |
| `-p` | A PID in the viewers, `strace`, `ktrace`, `vtop`. In `memwatch` it means per-process lines; in `workload`, sample priorities. |
| `-d` | Seconds in the viewers and `ktrace`. **Milliseconds** in `memwatch`. |
| `-s` | Slow motion in the viewers. In `schedviz` it is the chart's column width. |
| `-h` | Help in the viewers. Human-readable sizes in `free` and `df`. The ELF header in `readelf`. |
| Children | `ktrace` and the viewers follow children by default. `strace` needs `-f`. `pagewatch -p PID` needs `-f`. |

---

## 5. Project 4 measuring tools

These do not use the trace; they read the scheduler's own 1 ms record.

- `workload [-p] JOB...` starts CPU-burning jobs and reports how they were scheduled.
  `JOB` is `NAME:RUN[@ARRIVE][,io=BURST/SLEEP][,yield=Y]`, times in ms. Example: `A:100`, `B:10@10`, `I:60,io=2/10`.
- `schedviz JOB...` runs `workload` and draws the result as a Gantt chart with arrival, first run, completion, response and turnaround. `workload -p ... | schedviz` adds priorities.

---

## 6. When something goes wrong

| You see | What it means, what to do |
|---|---|
| `another program is tracing (one session at a time)` | A trace viewer is already running, perhaps on another console. Stop it. |
| `watching the whole system needs root` | Use `sudo`, or give a command of your own instead of `-a`. |
| `--- N events lost ---` | The trace buffer overflowed. Use a smaller run or record fewer kinds. |
| A viewer says the demo was not found | Give the full path: `/usr/demo/NAME`. |
| The viewer looks frozen | It is holding the system in step mode. Press SPACE to run or `q` to quit. |
| `lockwatch` shows `futex 0x...` instead of a mutex name | Start the program from `lockwatch` itself rather than attaching with `-p`. |
| `mallocwatch: no records` | The program did not call `malloc`. |
| `iowatch`: `no disk request was seen` | Everything came from memory; nothing reached the disk. |
| A process is killed with `out of memory` | kern36 has no swap. When no frame is free, the faulting process is killed. |
| `mmap` of a file fails | kern36 only supports anonymous `mmap`. |
| A prompt `kern36:/>` instead of a login | The kernel found no init program and started its built-in shell. Run `make fsimage`. |
| `/bin` is missing programs, or old versions run | `make fsimage`. |
| Boot prints `sched: policy X cannot run any process ... Using default instead.` | The policy's `pick_next` returned nothing (expected with Project 4 starter code). |
| `strace` shows `syscall_1201(...)` | The number is not in the built system call list. Check the list, then `make fsimage`. |
| Project 3: every test says ENOSYS | The kernel does not know the number: check the `syscall_list.h` step. |
| Project 3: the kernel panics on the bad-pointer tests | Some code wrote to the user's buffer directly instead of through `copy_to_user`. |
| Project 5: a test fails | The kernel prints the first mismatch as `lab5:` lines on the console. |
| Project 6: nothing moves | The test's watchdog reports who is sleeping where. |
| `make grade` says `the system stopped making progress` | Your code hung the kernel. The full console is in `build/grade/labN/boot-*/console.log`. |
| `make grade` says `the kernel panicked` | Read the panic line. `addr2line -e build/kernel.elf ADDRESS` turns the RIP into a file and line. |
| The QEMU window has captured the mouse | Ctrl+Alt+G. |

---

## 7. Debugging the kernel with gdb

Use the viewers first to find *which* call or fault misbehaves. Then:

    make debug                           # terminal 1: kern36 waits before its first instruction
    gdb -x labs/tools/kern36.gdb         # terminal 2, same folder: connects, stops at kmain

Type `continue`. For kernel code use `hbreak`, not `break`:

    hbreak sys_k36_getprocname
    hbreak syscall_c if f->rax == 59     # stop when anyone calls execve
    p cur_proc->name
    bt

`make run-term` runs kern36 with its console in your terminal (Ctrl+A then X quits). `make run-headless` writes the console to `build/serial.log`.

---

## 8. Running and grading

| Command | What it does |
|---|---|
| `make` | Build the kernel and boot disk. |
| `make run` | Run in a QEMU window. Rebuilds the system disk if a user program changed. |
| `make run-term` | Run with the console in your terminal. |
| `make run CMDLINE="..."` | Pass kernel options: `sched=fifo\|rr\|mlfq`, `net=off`, `pagefault=lab` (Project 5 stretch), `pipebuf=lab` (Project 6 stretch). |
| `make fsimage` | Rebuild the system disk. |
| `make grade PROJECT=n` | Build, boot headless, run project n's tests, print the score. |
| `sudo halt` (inside kern36) | Shut down cleanly so your files in `/home` reach the disk. |

Inside kern36: `man observing` is a short tour of the viewers, and every tool has a manual page (`man pagewatch`).
