# Observing kern36: watching operating-system concepts happen

Looking for the right tool for a question? `docs/which-tool.md` is the quick index; this page
is the tour.

## A five-minute tour

Six commands to type in order, on a kern36 console (log in as `student`; nothing needs root).
Every one is a viewer started in front of a demonstration program from `/usr/demo`; the
output below is real, shortened where marked `...`. Add `-s 300` to any of them to slow the
whole system down by 300 ms per event, or `-S` to step with the `s` key (SPACE runs on, `q`
quits). On a console the keys work without options; `-K` ignores them in scripts.

**1. The scheduler, narrated.** Three processes share the CPU; one line each time the
scheduler picks one ("process 21 now active, process 22 now active"):

    $ narrate -k run /usr/demo/sched-cpu-io 100 5
    sched-cpu-io: cpu computes 100 ms; io computes 1 ms and sleeps 9 ms, 5 times
    [  0.016] pid 21 (sched-cpu-io) is now running on the CPU for the first time; 1 other is ready: 22 (sched-cpu-io)
    [  0.026] pid 22 (sched-cpu-io) is now running on the CPU for the first time; 2 others are ready: 9 (netd), 21 (cpu)
    [  0.032] pid 9 (netd) is now running on the CPU; 2 others are ready: 21 (cpu), 20 (sh)
    [  0.032] pid 21 (cpu) is now running on the CPU; 1 other is ready: 20 (sh)
    [  0.044] pid 22 (io) is now running on the CPU; 1 other is ready: 21 (cpu)
    ...

**2. fork, step by step.** Type `narrate -S -k proc /usr/demo/proc-fork-wait` and press `s`
once per event; the program is really stopped between the keys. The same events at full speed:

    $ narrate -k proc /usr/demo/proc-fork-wait
    [  0.002] the viewer starts /usr/demo/proc-fork-wait as pid 24 (it forked, then called exec)
    [  0.005] pid 24 (proc-fork-wait) calls fork: new child pid 25, a copy of itself
    [  0.035] pid 25 (proc-fork-wait) exited with 7; it is a zombie until its parent pid 24 (proc-fork-wait) collects it with wait
    [  0.036] pid 24 (proc-fork-wait) collects its child pid 25 (proc-fork-wait) with wait (it exited with 7); it was a zombie for 483 us

**3. A page fault and its translation.** The first touch of a page; the four-level walk
that the kernel then did, level by level:

    $ pagewatch -w /usr/demo/vm-demand-zero 2
    ...
    [   0.018] vm-demand-zero(27)  #1 page fault: write to 0x7ffeffffd000 (mmap rw-) -> demand-zero: new zeroed frame 0xb26000, +2 page-table pages
    translation of 0x00007ffeffffd000 after the fault
      split: PML4 index 255, PDPT index 507, PD index 511, PT index 509, offset 0x000
      level 4 PML4 table at phys 0xafc000    entry [255] = 0x0000000000b08027  P W U A
      level 3 PDPT table at phys 0xb08000    entry [507] = 0x0000000000b24007  P W U
      level 2 PD   table at phys 0xb24000    entry [511] = 0x0000000000b25007  P W U
      level 1 PT   table at phys 0xb25000    entry [509] = 0x8000000000b26007  P W U NX
      => 4 KiB page at frame 0xb26000 + offset 0x0 = physical 0xb26000; writable, user, no-execute

**4. Copy-on-write.** fork shares the pages; only the pages somebody writes are copied:

    $ pagewatch /usr/demo/vm-cow 4 2
    ...
    [   0.018] vm-cow(29)  fork -> child 30: 13 pages now shared copy-on-write (6 made read-only in both), 9 page-table pages for the child; ...
    [   0.018] vm-cow(30)  #2 page fault: write to 0x7ffeffffb000 (mmap rw-) -> copy-on-write: frame 0xb69000 (shared by 2) copied to new frame 0xb7f000
    [   0.018] vm-cow(30)  #3 page fault: write to 0x7ffeffffd000 (mmap rw-) -> copy-on-write: frame 0xb6b000 (shared by 2) copied to new frame 0xb80000
    [   0.020] vm-cow(29)  #7 page fault: write to 0x7ffeffffb000 (mmap rw-) -> copy-on-write, nobody else uses frame 0xb69000 any more: made writable, no copy

**5. A pipe blocking.** A fast producer fills the pipe, a slow consumer makes room:

    $ lockwatch /usr/demo/sync-prodcons -n 6 -d 100
    [    0.017606] sync-prodcons(32) BLOCKS writing 4096 bytes to pipe 6: it is full (16384 of 16384 bytes used)
    [    0.017686] sync-prodcons(32) sleeps on "pipe 6 not_full" until somebody signals it (its lock is released while it sleeps)
    [    0.114586] sync-prodcons(33) wakes everybody waiting on "pipe 6 not_full" (1 process)
    [    0.117815] sync-prodcons(32) continues writing pipe 6 after waiting 100.1 ms: 4096 bytes transferred
    ...

**6. A journal commit.** The data goes into the journal first, then the commit record, and
only then is it safe:

    $ iowatch -j /usr/demo/io-fsync
    ...
    [    0.019282] journal: committing transaction 145: step 1, its 13 blocks are written to the JOURNAL first (log block 253 on)
    [    0.020547] io-fsync(35)  write     4 KiB at sector 2024     of ahci1: 146 us  (jump of -30264 sectors)  [journal]
    ...
    [    0.023908] journal: step 2: the copies in the journal are on the disk (flushed); transaction 145 still has NO commit record, so after a crash it would be ignored
    [    0.024127] journal: step 3: the commit record of transaction 145 is written (journal block 267)
    [    0.024475] journal: transaction 145 is COMMITTED and flushed: it survives a crash now, even though its blocks are not at their home places yet
    ...

**7. Threads waiting for each other.** Two threads, one mutex: the kernel hears of the lock
only when a thread must wait and when the holder wakes it ("31:33" is process 31, thread 33):

    $ lockwatch /usr/demo/thread-race -l -n 300000
    [    0.017466] thread-race(37:39) must WAIT for mutex counter_lock: another thread holds it
    [    0.017561] thread-race(37:38) releases mutex counter_lock and wakes thread-race(39) (1 waiting)
    [    0.023079] thread-race(37:39) wakes up from mutex counter_lock after 5.6 ms and tries to take it again
    ...

`demo` lists all the demonstration programs, `demo -i NAME` says what each shows and what
to point at; `man observing` is this tour inside the system.

**Two terminals: the program on one console, the viewer on another.** kern36 has four
virtual consoles with a login each (`man tty`, docs/io.md section 6). Log in on tty1, start
the program there, press **Alt+F2** (or **Alt+Right**; on a Mac in UTM: Option+Right), log
in on tty2 and watch it with `-p PID`:

    tty1 $ sh -c 'echo $$; sleep 10; exec /usr/demo/proc-fork-wait'
    31
    (Alt+F2)
    tty2 $ narrate -S -k proc -p 31          # s = one step, SPACE = run, q = quit

While the viewer holds the system, its keys still reach it on tty2, and you can switch to
tty1 (Alt+F1, Alt+Left) to show the program waiting and back (Alt+F2) to step on; the
viewer's screen is as you left it. The same works with `top`, `pagewatch -p`,
`lockwatch -p` ... in the second console. `chvt N` switches from a shell, `chvt -q` tells
which console is shown; Ctrl+C acts only on the console you are looking at.


ECE 3600 follows OSTEP, and every topic of the course can be shown on the running system:
the scheduler picking processes, fork/exec/wait, page faults one at a time, locks, disk
I/O and the journal. This page is the entry point; each area has a lecture guide with the
commands to type, real output and what to say.

## How it works

The kernel records events into a ring buffer (docs/tracing.md): system calls,
interrupts and faults since round 1, and since round 2 the concepts themselves: a process
becomes ready, is picked, stops running and why (kinds 16-23), fork/exec/exit/wait/orphans,
signals and threads being created or ending (24-31), virtual memory (32-47) and
synchronization, disk I/O and the file system (48-63), and threads waiting for and waking
each other through futexes (8-10). Each hook costs one predictable test when tracing is off. The viewers
below start a session for one command (`VIEWER CMD...`), a process (`-p PID`) or, as
root, the whole system (`-a`), and turn every event into plain words, one line per event.
They share one library, `user/lib/watch.{c,h}`, so their options and keys are the same.

To make things slow enough to talk about, the kernel can PACE the system: hold it after
each event of chosen kinds for some milliseconds (slow motion, `-s MS`) or until a key is
pressed (step mode, `-S`). While held, no watched process runs, processes that wake up
wait, and the scheduling policy is frozen; the viewer, the keyboard and the screen keep
working, so the keys always answer: SPACE pause/run, `s` or ENTER one event, `+`/`-`
faster/slower, `q` quit, Ctrl+C stops at once. A hold can never hang the machine: it ends
when the viewer continues, exits or is killed, and a watchdog releases it if the viewer
stops answering for 10 s (docs/tracing.md section 12). Wall-clock time goes on during a
hold; the viewers show times with the held time taken out.

Practical tips: boot with `net=off` (in `kern36.cfg` or `make run CMDLINE=...`) to remove
the network thread `netd`, which wakes every 10 ms, from the pictures; `demo` lists the
demonstration programs, `demo -i NAME` says what each shows; `sched=fifo|rr|mlfq` on the
command line selects a policy, and root can switch at run time (`schedwatch -P`).

## Viewers

| Viewer | Shows | Options of its own | Manual |
|---|---|---|---|
| `narrate` | every kernel event of scheduling, processes, memory, locks and I/O as a sentence | `-k KINDS`, `-T` | narrate(1) |
| `schedwatch` | scheduling decisions with the ready queue, Gantt chart, times; switches policy | `-b`, `-P fifo,rr,mlfq` | schedwatch(1) |
| `procwatch` | the process tree as it changes: zombies, orphans | `-b` | procwatch(1) |
| `pagewatch` | every page fault, region, frame; fork/exec/mmap/brk | `-w` translation, `-m` map, `-A` frames, `-f` | pagewatch(1) |
| `memwatch` | physical memory over time, per process | `-b`, `-p`, `-d MS`, `-n N`, `-t N` | memwatch(1) |
| `mallocwatch` | the malloc heap after every call (its own `-s`, `-S`: ENTER per call, no kernel pacing) | `-v`, `-w WIDTH` | mallocwatch(1) |
| `lockwatch` | locks, condition variables, pipes that block, pthread mutexes/condition variables/semaphores that make a thread wait; summary | `-q`; `-a CMD` system-wide while CMD runs | lockwatch(1) |
| `iowatch` | every disk request, sequential or a jump; the journal | `-j`, `-q`; `-a CMD` | iowatch(1) |
| `strace`, `ktrace`, `dmesg` | system calls, every entry into the kernel, the kernel log | see docs/tracing.md | strace(1), ktrace(1), dmesg(1) |

`narrate`, `schedwatch`, `procwatch`, `pagewatch`, `lockwatch` and `iowatch` share the
common options of `user/lib/watch.h`: `CMD [ARG...]`, `-p PID`, `-a`, `-s MS`, `-S`, `-o FILE`,
`-d SECONDS`, `-v`, `-K`, and the keys SPACE, `s`/ENTER, `+`, `-`, `q`. In `pagewatch` the
frame accounting is `-A` (`-a` is the whole system, as everywhere).

## Topics, tools and demos

| Topic (OSTEP chapter) | Tools | Demos (`/usr/demo`) | Guide |
|---|---|---|---|
| limited direct execution, system calls (6) | `strace`, `ktrace`, `narrate -k syscall` | | docs/tracing.md |
| processes: fork, exec, wait (5) | `narrate -k proc`, `procwatch` | proc-fork-wait, proc-exec | docs/observe-sched.md |
| zombies and orphans (5) | `procwatch`, `narrate -k proc` | proc-zombie, proc-orphan | docs/observe-sched.md |
| fork growth, process limits (5) | `procwatch` | proc-fork-bomb-limited | docs/observe-sched.md |
| signals (5) | `narrate -k signal` | proc-signal | docs/observe-sched.md |
| FIFO, SJF, RR, response and turnaround (7) | `schedwatch`, `schedwatch -P fifo,rr`, `workload`/`schedviz` (lab 4) | sched-convoy, sched-cpu-io | docs/observe-sched.md |
| MLFQ (8) | `narrate -k run,prio`, `schedwatch -P mlfq,rr` | sched-interactive, sched-cpu-io | docs/observe-sched.md |
| every kind at once | `narrate -k all` | any | this page |
| paging, page faults, TLB (18-23) | `pagewatch`, `memwatch` | vm-demand-zero, vm-stack-growth, vm-mmap, vm-brk, vm-sparse, vm-locality, vm-segfault | docs/observe-vm.md |
| copy-on-write (fork, 5 and 21) | `pagewatch` | vm-cow | docs/observe-vm.md |
| memory allocation (17) | `mallocwatch` | alloc-coalesce, alloc-fragmentation, vm-brk | docs/observe-vm.md |
| locks and condition variables (28-30) | `lockwatch` | sync-race, sync-prodcons, sync-pipe-eof, sync-deadlock | docs/observe-iosync.md |
| threads, races, mutexes, condition variables (26-30) | `lockwatch`, `ps -L`, `top -H`, `narrate -k thread,futex` | thread-race, thread-prodcons (`-m if`, `-m onecv`) | docs/observe-iosync.md section 5 |
| semaphores (31) | `lockwatch` | thread-sem | docs/observe-iosync.md section 5 |
| deadlock (32) | `lockwatch` | thread-deadlock, sync-deadlock | docs/observe-iosync.md |
| disk I/O, sequential and random (36-37) | `iowatch` | io-sequential, io-random | docs/observe-iosync.md |
| journaling, crash consistency (42) | `iowatch -j` | io-fsync, io-journal-crash.sh (a script, see the guide) | docs/observe-iosync.md |

Manual pages: observing(7), narrate(1), schedwatch(1), procwatch(1), pagewatch(1),
memwatch(1), mallocwatch(1), lockwatch(1), iowatch(1), demo(1), k36_trace_ctl(2).
