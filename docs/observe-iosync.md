# Watching concurrency and persistence: lockwatch and iowatch

kern36 can show, live, what its locks, condition variables and pipes are doing, and what
its disk and its journaled filesystem are doing. This is a lecture guide: for each OSTEP
topic it gives the command to type, real output captured from kern36 under QEMU, and what
to point at. The tracing core (records, sessions, masks) is described in `tracing.md`.

| Program | What it shows |
|---|---|
| `lockwatch [CMD... \| -p PID \| -a]` | lock acquire/wait/release, condition variable sleep/signal/broadcast, pipe block/wake/EOF/EPIPE; the threads of a pthread program waiting for and waking each other (mutexes, condition variables, semaphores, join) |
| `iowatch [-j] [CMD... \| -a]` | every disk request with its time and whether it was sequential; with `-j` the journal steps as well |

Options. `lockwatch`: `-v` also show uncontended acquire/release and signals that woke
nobody, `-q` summary only, `-a CMD` watch the whole system while CMD runs, `-p PID` attach
to a running process, `-d SECS` stop after SECS. `iowatch`: `-j` show the journal (FS events;
writes are tagged `[journal]` or `[home]`), `-v` also mount-time replay lines, `-q`, `-a CMD`.

Code: `kernel/trace/trace_iosync.c` (record builders), hooks in `kernel/sched/sched.c`,
`kernel/proc/thread.c` (futexes),
`kernel/ipc/pipe.c`, `kernel/block/block.c`, `fs/k36fs/journal.c`, `fs/k36fs/super.c`,
`kernel/fs/k36fs_glue.c`; formatting in `user/lib/tracefmt_iosync.c`; viewers
`user/bin/{lockwatch,iowatch}.c`; demos in `user/demo/`; tests in
`kernel/tests/observe-iosync/` (`run.sh`). Manual pages: lockwatch(1), iowatch(1).

The demos are installed in `/usr/demo` (`demo` lists them); the test image also has them in
`/usr/demo/`. Below, commands use `/usr/demo/`.

## 1. Locks and races (OSTEP 26-28)

    lockwatch /usr/demo/sync-race

    2 processes each add 1 to a shared counter 20 times, without a lock
    counter = 20, expected 40: updates were LOST (a race condition)
    2 processes each add 1 to a shared counter 20 times, with a lock
    counter = 40, expected 40: no update lost

Point at: the same program, the same loop; only the lock differs. The demo uses a pipe
holding one byte as its lock (take = read the byte, release = write it back), because that
is something two processes can share. So the lock events you see are the pipe's own:

    lockwatch /usr/demo/sync-race -l -n 2
    [5.986911] sync-race(31) BLOCKS reading pipe 7: it is empty and a writer is still connected
    [5.987110] sync-race(30) wakes everybody waiting on "pipe 7 not_empty" (1 process)
    [5.987163] sync-race(31) wakes up from "pipe 7 not_empty" after 250 us (it must take its lock again)
    [5.987170] sync-race(31) sleeps on "pipe 7 not_empty" until somebody signals it ...

Note the second sleep right after the wake-up: the condition was false again when the
sleeper got the lock back. That is Mesa semantics, and why every wait is in a `while` loop.

The pipe-and-process demos (`sync-*`) predate kern36's threads and stay because they show
the kernel's own locks inside a pipe; the same programs with real pthreads are in section 5.

The kernel's own mutexes are almost never contended on one CPU with no kernel preemption
(`pipe N lock` shows 0 "had to wait"). Real contention exists only in the Lab 6 kernel
threads: `lockwatch -a lab6test counter` (see `tests/ios_pipe.c`, case lab6) showed 80000
acquisitions, 3 that had to wait, longest wait 245 ms.

## 2. Condition variables and the bounded buffer (OSTEP 30)

    lockwatch /usr/demo/sync-prodcons -n 7 -d 100

    producer: writing item 5
                consumer: took item 1
    [0.848991] sync-prodcons(21) BLOCKS writing 4096 bytes to pipe 5: it is full (16384 of 16384 bytes used)
    [0.848991] sync-prodcons(21) sleeps on "pipe 5 not_full" until somebody signals it (its lock is released while it sleeps)
    [0.849338] sync-prodcons(22) wakes everybody waiting on "pipe 5 not_full" (1 process)
    [0.850583] sync-prodcons(21) wakes up from "pipe 5 not_full" after 1.5 ms (it must take its lock again)
    [0.850762] sync-prodcons(21) continues writing pipe 5 after waiting 1.7 ms: 4096 bytes transferred

Point at: the pipe is the bounded buffer (16 KiB), `not_full` and `not_empty` are the two
condition variables, and "its lock is released while it sleeps" is `cond_wait` atomically
releasing the mutex. The producer outruns the consumer, fills the buffer, and sleeps until
the slow consumer makes room.

## 3. Pipe end of file and broken pipe

    lockwatch /usr/demo/sync-pipe-eof eof        (modes: eof, forgot, epipe)

`eof`: the last writer closes and the sleeping reader is woken and sees end of file.
`forgot`: the reader never sees EOF because some process still holds a write end open; the
summary's per-pipe table shows the reader blocked and no EOF. `epipe`: writing to a pipe
whose readers are gone gives "broken pipe" (EPIPE) and SIGPIPE.

## 4. Deadlock (OSTEP 32), safely

    lockwatch /usr/demo/sync-deadlock

    A (pid 30): waiting for a message from B
    B (pid 31): waiting for a message from A
    [12.983509] sync-deadlock(30) BLOCKS reading pipe 9: it is empty and a writer is still connected
    [12.983692] sync-deadlock(31) BLOCKS reading pipe 10: it is empty and a writer is still connected
    [16.010425] sync-deadlock(30) stops waiting on "pipe 9 not_empty" after 3.02 s: a signal interrupted it
    DEADLOCK: both processes were still waiting after 3 s; I ended them

Each process waits for the other; both sleep, nobody holds a CPU, nothing is signalled.
The parent kills them after 3 s so the machine is never stuck. `sync-deadlock -f` shows the
fix (both read in the same order). The summary shows "longest sleep 3.02 s" for both pipes.

## 5. Threads: pthread mutexes, condition variables, semaphores (OSTEP 26-32)

kern36 has POSIX threads (docs/process.md "Threads"), and the four `thread-*` demos are the
book's programs with real pthreads. A pthread lock is a word in user memory: taking a free
one is one atomic instruction and the kernel never hears of it. Only a thread that must
wait asks the kernel to sleep (`futex` FUTEX_WAIT), and the thread that releases or signals
asks it to wake the sleeper (FUTEX_WAKE). lockwatch shows exactly those moments, so what you
see IS the contention. A thread other than the main one is shown as `name(PID:TID)`. When
lockwatch starts the program itself, it names the words after the program's variables (the
demos keep their symbol table); otherwise it prints their addresses.

    lockwatch /usr/demo/thread-race -l -n 300000

    [    0.007749] thread-race(37) waits for thread 38 to end (pthread_join)
    [    0.017466] thread-race(37:39) must WAIT for mutex counter_lock: another thread holds it
    [    0.017561] thread-race(37:38) releases mutex counter_lock and wakes thread-race(39) (1 waiting)
    [    0.023024] thread-race(37:38) ends; thread-race(37), waiting to join it, is woken
    [    0.023079] thread-race(37:39) wakes up from mutex counter_lock after 5.6 ms and tries to take it again
    2 threads each add 1 to a shared counter 300000 times, with a mutex
    counter = 600000, expected 600000: no update lost

Point at: 600000 lock/unlock pairs and only a handful of lines. The timer preempted thread
38 while it held `counter_lock`; thread 39 found it locked and slept; 38's unlock saw a
waiter and woke it. Without `-l` (`thread-race`) the counter is far below 2 x COUNT: the
timer interrupts a thread between its load and its store (OSTEP Figure 26.6), and under
`sched=fifo`, which never preempts, nothing is lost. `lockwatch -q` gives the summary only:

    thread object (process:name) kind                 sleepers     woken timeouts  longest sleep
    32:thread 33               thread                      1         0        0        52.0 ms
    32:counter_lock            mutex                       3         3        0        10.0 ms

Producer/consumer with a mutex and two condition variables (OSTEP Figure 30.12), slowed
down to two items a consumer:

    lockwatch /usr/demo/thread-prodcons -n 4 -w 2

    [    0.009177] thread-prodcons(42:44) sleeps on condition variable fill until another thread signals it (its mutex is released while it sleeps)
    [    0.009199] thread-prodcons(42:45) sleeps on condition variable fill until another thread signals it (its mutex is released while it sleeps); 1 other already waiting
    [    0.009289] thread-prodcons(42:46) signals condition variable fill: wakes thread-prodcons(44)
    [    0.009318] thread-prodcons(42:46) sleeps on condition variable empty until another thread signals it (its mutex is released while it sleeps)
    [    0.009328] thread-prodcons(42:44) wakes up from condition variable fill after 150 us (it must take its mutex again, then re-check its condition)
    [    0.009372] thread-prodcons(42:44) signals condition variable empty: wakes thread-prodcons(46)

The broken versions from the book are options: `thread-prodcons -m if -n 40` (`if` instead
of `while`, Figure 30.8) reports "consumer 2 was woken, did not re-check (an `if`), and
found the buffer EMPTY: another consumer took the item first" (14 times in 40 items in our
run); `thread-prodcons -m onecv` (one condition variable, Figure 30.10) ends in "STUCK:
nothing moved for 2 s after 1 items. The producer and every consumer are asleep on the one
condition variable ...": a watchdog thread notices and ends the program. Run it as
`lockwatch -s 300 /usr/demo/thread-prodcons -m onecv -n 50` to watch the consumer wake the other
consumer instead of the producer, in slow motion.

Semaphores (OSTEP 31): `thread-sem` (a parent waits for its child thread) and
`lockwatch /usr/demo/thread-sem -b -n 50` (the bounded buffer with `empty`, `full` and a binary
semaphore as the lock: "must WAIT on semaphore empty: its value is 0", "posts semaphore
empty: wakes ...").

Deadlock (OSTEP 32) with two mutexes taken in opposite orders, safely:

    lockwatch /usr/demo/thread-deadlock

    T1: holds lock_a
    T2: holds lock_b
    [    0.109573] thread-deadlock(31:32) must WAIT for mutex lock_b: another thread holds it (for at most 2.99 s)
    [    0.111040] thread-deadlock(31:33) must WAIT for mutex lock_a: another thread holds it (for at most 3.99 s)
    T1: waited 3 s for lock_b, while the other thread waits for the mutex I hold: DEADLOCK; giving up and releasing lock_a
    [    3.109335] thread-deadlock(31:32) stops waiting on mutex lock_b after 2.99 s: the time-out expired
    [    3.111070] thread-deadlock(31:32) releases mutex lock_a and wakes thread-deadlock(33) (1 waiting)

Point at the three seconds of silence: both threads sleep, neither can wake the other. The
threads wait with `pthread_mutex_timedlock`, so the machine is never stuck; `-f` takes the
locks in one order and shows a short wait instead.

The same events are in `narrate -k futex` (and `-k sync`), and `narrate -k thread` shows
threads being created and ending. While a demo runs, `ps -L` or `top -H` in a second console
(Alt+F2) lists its threads: the main thread S (in pthread_join), the workers R or S.

Slow motion and steps work as for the pipe events: `lockwatch -s 500 /usr/demo/thread-race -l -n
100000` holds the system after every wait and wake-up. The events are kinds 8-10 of
`user/include/k36_trace.h` (mask `K36TR_M_SYNC`; `u.futex`: the word's address, the process,
the value expected, waiters, woken threads, time asleep, the result, and the C library's
hint of what the word is), recorded in `kernel/proc/thread.c` behind one test of
`trace_on`; a program built with musl shows them as "futex 0x...", since only kern36's C
library passes the hint.

## 6. I/O devices and the request pattern (OSTEP 36-37, 40)

    iowatch /usr/demo/io-sequential
    [40.856117] io-sequential(57) read 4 KiB at sector 34168 of ahci1: 36 us  (sequential)
    [40.856171] io-sequential(57) read 4 KiB at sector 34176 of ahci1: 35 us  (sequential)
    sequential: 38 of 41 requests start where the previous one ended (92%)

    iowatch /usr/demo/io-random
    [44.792343] io-random(59) read 4 KiB at sector 34152 of ahci1: 69 us  (jump of +24 sectors)
    [44.792413] io-random(59) read 4 KiB at sector 33984 of ahci1: 52 us  (jump of -176 sectors)
    read requests 42, ... time 5.3 ms
    sequential: 8 of 41 requests start where the previous one ended (19%)

Same amount of data. Point at the "jump of N sectors" and the total time (2.5 ms against
5.3 ms). The gap is small because QEMU's disk is a file in the host's cache; on a spinning
disk the jumps are seeks and the gap is a factor of 100. Each request is 8 sectors of 512
bytes (one 4 KiB block). The driver is polled DMA: the CPU starts the request and waits.

## 7. Durability: write is not fsync (OSTEP 39)

    iowatch -j /usr/demo/io-fsync

    wrote 46 bytes to /tmp/io-fsync.txt: they are in memory, not yet safe
    fsync returned: /tmp/io-fsync.txt is durable (journal committed)
    ...
    flush  requests 3, time 1.1 ms
    writes into the journal area: 9, writes to home locations: 1

After `write` nothing reaches the disk. `fsync` triggers the journal commit and the disk
write-cache flushes (`flush ... everything written so far is now safe`).

## 8. Crash consistency and journaling (OSTEP 42)

    iowatch -j /usr/demo/io-fsync

    journal: transaction 254 begins: filesystem changes are collected in memory first
    journal: block 515 was changed and joins transaction 254 (1 block so far)
    io-fsync(23) asked ahci1 to make everything durable (fsync/sync): the journal commits
    journal: committing transaction 254: step 1, its 7 blocks are written to the JOURNAL first (log block 195 on)
    io-fsync(23)  write 4 KiB at sector 1560 of ahci1: 212 us  [journal]
    journal: step 2: the copies in the journal are on the disk (flushed); transaction 254 still has NO commit record, so after a crash it would be ignored
    journal: step 3: the commit record of transaction 254 is written (journal block 203)
    journal: transaction 254 is COMMITTED and flushed: it survives a crash now, even though its blocks are not at their home places yet

This is write-ahead logging in three steps: body, flush, commit record, flush. The
checkpoint (copying committed blocks to their home places, then freeing the log space)
happens later, only under log pressure, cache pressure or unmount: `iowatch -j` then shows
`checkpoint` lines and writes tagged `[home]`. The test `ios_fs checkpoint` (400 files)
provokes one. 100 fsyncs made 901 journal writes and 125 home writes: with fsync, the
journal is where the I/O goes.

Note on K36FS being "ordered" mode: file data blocks are written to their home place
before the transaction commits, so data writes appear as `[home]` before the journal
writes. Only metadata goes through the log.

### The crash demo

    sh user/demo/io-journal-crash.sh BUILD_DIR   (host side; runs tests/journal_crash_demo.py)

It boots kern36, writes five files with fsync and one without, kills QEMU (as if the power
failed), boots again, and shows the mount-time recovery (`iowatch -j -v` shows the REPLAY
lines: which transactions were found committed and replayed) and that the fsynced files
are there while the unsynced one is gone. Files are in `/root` because `/tmp` is cleared at
boot. A fsck after a clean shutdown reports the image clean.

## What kern36 cannot show

- Who HOLDS a pthread mutex: the kernel sees a thread wait and another wake it, not the
  uncontended takes and releases (they make no system call); the holder is named only when
  its unlock wakes a waiter.
- Spin locks and other busy-waiting synchronization: they never enter the kernel.
- Contention on kernel locks beyond the Lab 6 threads (one CPU, no kernel preemption).
- Disk scheduling, seek time, rotation, RAID: QEMU's disk has no mechanical delay, so
  "jump of N sectors" is the only hint of seeks.
- Disk interrupts: the AHCI driver polls, so there is no interrupt-driven completion.
- File data cache hits and misses: no events are emitted for the buffer cache.
- Discarded or aborted transactions, and individual revoke records beyond the block events.
- The trace has 4096 slots; a fast loop can lose events (the viewers print "N lost").
- Process names are taken at exec: a forked child still shows its parent's name until it
  execs (for example `iowatch(57)` lines just before `io-sequential(57)`).

## Slow motion and steps

Both viewers run on `user/lib/watch.h`, so they have the options and keys of every viewer
(docs/observing.md): `-s MS` holds the whole system for MS milliseconds after each
event shown, `-S` holds it until you press `s` or ENTER (SPACE runs on, `q` quits), `-o FILE`
keeps a copy of the output, `-d SECONDS` ends the watching. The kernel really stops the
traced program, so `lockwatch -s 500 CMD` shows a blocked writer waiting while the
reader's turn comes, in slow motion. Without `-v` lockwatch paces only the events it
shows (a contended lock, a sleep, a wake-up, the pipe events); the uncontended takes and
releases of `-v` are paced too only with `-v`. Lines that belong to a paced event (a
broadcast that wakes somebody) are shown together with it. iowatch paces every finished disk
request, and with `-j` the journal steps. `-a CMD` (both viewers) watches the whole system
while CMD runs.

Changes from the first version: `-v` may be repeated, `-q` and `-j` are the viewers' own
letters, and `-a` with a command is kept.

## Tests

`kernel/tests/observe-iosync/run.sh BUILD_DIR` (56 checks): a blocked pipe writer gives
BLOCK then WAKE in order; write plus fsync gives journal begin and commit
in order, with BLKIO writes to the journal before home; with tracing off there are no events
and `getpid` costs the same 309 instructions (322 since the thread system calls made the
system call table's binary search one step longer for getpid; see docs/observe-vm.md "Cost");
EPIPE; the Lab 6 threads; the crash demo.
Host unit test of the formatter: `make -C kernel/tests/observe-iosync/host`.

The thread events are checked by `kernel/tests/threads/run.sh` (docs/process.md,
"Verification"): `lockwatch /usr/demo/thread-deadlock` must show both threads WAITing for the named
mutexes, the time-out and the wake-up; `lockwatch -s 30 /usr/demo/thread-prodcons` (slow motion with
threads) must show the condition-variable sleeps, signals and wake-ups and let all items
through; `narrate -k thread,futex /usr/demo/thread-sem` must show a thread created and ending.
