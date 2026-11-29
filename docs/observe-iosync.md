# Watching concurrency and persistence: lockwatch and iowatch

kern36 can show, live, what its locks, condition variables and pipes are doing, and what
its disk and its journaled filesystem are doing. This is a lecture guide: for each OSTEP
topic it gives the command to type, real output captured from kern36 under QEMU, and what
to point at. The tracing core (records, sessions, masks) is described in `tracing.md`.

| Program | What it shows |
|---|---|
| `lockwatch [CMD... \| -p PID \| -a]` | lock acquire/wait/release, condition variable sleep/signal/broadcast, pipe block/wake/EOF/EPIPE |
| `iowatch [-j] [CMD... \| -a]` | every disk request with its time and whether it was sequential; with `-j` the journal steps as well |

Options. `lockwatch`: `-v` also show uncontended acquire/release and signals that woke
nobody, `-q` summary only, `-a CMD` watch the whole system while CMD runs, `-p PID` attach
to a running process, `-d SECS` stop after SECS. `iowatch`: `-j` show the journal (FS events;
writes are tagged `[journal]` or `[home]`), `-v` also mount-time replay lines, `-q`, `-a CMD`.

Code: `kernel/trace/trace_iosync.c` (record builders), hooks in `kernel/sched/sched.c`,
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

## 5. I/O devices and the request pattern (OSTEP 36-37, 40)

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

## 6. Durability: write is not fsync (OSTEP 39)

    iowatch -j /usr/demo/io-fsync

    wrote 46 bytes to /tmp/io-fsync.txt: they are in memory, not yet safe
    fsync returned: /tmp/io-fsync.txt is durable (journal committed)
    ...
    flush  requests 3, time 1.1 ms
    writes into the journal area: 9, writes to home locations: 1

After `write` nothing reaches the disk. `fsync` triggers the journal commit and the disk
write-cache flushes (`flush ... everything written so far is now safe`).

## 7. Crash consistency and journaling (OSTEP 42)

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

- User-level threads and pthread locks: there are none; processes and pipes stand in.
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
and `getpid` costs the same 309 instructions; EPIPE; the Lab 6 threads; the crash demo.
Host unit test of the formatter: `make -C kernel/tests/observe-iosync/host`.
