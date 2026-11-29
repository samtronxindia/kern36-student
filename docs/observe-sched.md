# Lecture guide: watching the scheduler and processes (OSTEP chapters 5, 7, 8)

What this gives you in class: type one command, and the projector shows, one sentence per
line, what the kernel does with processes: who is created, who runs, who waits and for
what, who is preempted, who becomes a zombie. Slow it down (`-s MS`) or step through it
one event per key (`-S`, then `s`). Background: docs/observing.md; the kernel side:
docs/tracing.md section 12. Every output below was captured on kern36 under QEMU (pids and
milliseconds differ from run to run; `netd`, the network thread, appears because the
image boots with networking: boot with `net=off` for cleaner pictures).

Tools: `narrate` (every event as a sentence), `schedwatch` (one line per scheduling
decision, a Gantt chart and the OSTEP metrics at the end), `procwatch` (the process tree
as it changes), `demo` (the demonstration programs in /usr/demo). Keys while watching:
SPACE pause/run, `s` or ENTER one event, `+`/`-` faster/slower, `q` quit.

Switching the policy: boot with `sched=fifo|rr|mlfq` (`make run CMDLINE="sched=fifo"`, or
the first line of `\kern36.cfg` on the boot disk), or, as root, at run time:
`schedwatch -P fifo,rr,mlfq CMD` runs CMD once under each policy and switches back
(k36_trace_ctl `K36TR_SETSCHED`; the waiting processes move to the new policy's queue in
the order they joined). The default policy (`default`) is a round robin like `rr`.

## 1. fork and wait (OSTEP 5.1, 5.2): `demo proc-fork-wait`

    # narrate /usr/demo/proc-fork-wait
    [  0.006] the viewer starts /usr/demo/proc-fork-wait as pid 19 (it forked, then called exec)
    [  0.007] pid 19 (proc-fork-wait) calls fork: new child pid 20, a copy of itself
    [  0.007] pid 20 (proc-fork-wait) is new and joins the ready queue
    [  0.008] pid 19 (proc-fork-wait) is blocked: waiting for one of its children to exit
    [  0.008] pid 20 (proc-fork-wait) is now running on the CPU for the first time; 1 other is ready: 9 (netd)
    [  0.038] pid 20 (proc-fork-wait) exited with 7; it is a zombie until its parent pid 19 (proc-fork-wait) collects it with wait
    [  0.039] pid 20 (proc-fork-wait) sends SIGCHLD to pid 19 (proc-fork-wait); it ignores it: discarded
    [  0.039] pid 19 (proc-fork-wait) wakes up: a child exited (woken by pid 20 (proc-fork-wait)); it goes to the ready queue
    [  0.049] pid 19 (proc-fork-wait) collects its child pid 20 (proc-fork-wait) with wait (it exited with 7); it was a zombie for 10 ms

What to say: fork creates a second process running the same program (the child's
output says fork returned 0 there); `wait` blocks the parent, the child's exit wakes it;
between exit and wait the child is a zombie. Line 1 is the viewer starting your program: it forks, and
the child calls exec. Step through it with `narrate -S -k proc /usr/demo/proc-fork-wait`.

## 2. Zombies and orphans: `demo proc-zombie`, `demo proc-orphan`

    # procwatch /usr/demo/proc-zombie 1
    [  0.010] pid 20 (proc-zombie) exited with 3; it is a zombie until its parent pid 19 (proc-zombie) collects it with wait
      19 proc-zombie                     blocked: a timer (sleeping)
      `- 20 proc-zombie                  ZOMBIE (exited with 3): waits for its parent to call wait
    ...  (the demo runs ps: 20 proc-zombie <defunct>)
    [  1.021] pid 19 (proc-zombie) collects its child pid 20 (proc-zombie) with wait (it exited with 3); it was a zombie for 1011 ms

    # procwatch -b /usr/demo/proc-orphan
    [  0.105] pid 23 (proc-orphan) exited with 0; it is a zombie until its parent pid 22 (procwatch) collects it with wait; its child becomes an orphan
    [  0.105] pid 24 (proc-orphan) is an orphan: its parent pid 23 (proc-orphan) exited; init (pid 1) adopts it
    [  0.708] pid 24 (proc-orphan) exited with 0; it is a zombie until its parent pid 1 (init) collects it with wait
    [  0.710] pid 1 (init) collects its child pid 24 (proc-orphan) with wait (it exited with 0); it was a zombie for 1 ms

What to say: a zombie keeps only its process-table entry (pid, status, CPU time) for the
parent; if the parent never waits, zombies pile up. An orphan's new parent is init, which
always waits, so orphans never stay zombies.

## 3. exec (OSTEP 5.3): `demo proc-exec`

    # demo proc-exec
    proc-exec: pid 41. First fork + exec + wait, as a shell runs a command:
      echo: hello from /bin/echo, a new program in the child
    proc-exec: now exec without fork: this process becomes the shell
    proc-exec: I am pid 41, now calling execv("/bin/sh", ...)
    sh: I am pid 41: the same process, a new program

Under `narrate -k proc` the line to point at is "calls exec: it now runs /bin/sh (same
pid, new program)".

## 4. Signals (OSTEP 5.5): `demo proc-signal`

    # narrate -k signal /usr/demo/proc-signal
    ... pid 32 (proc-signal) sends SIGUSR1 to pid 31 (proc-signal); pending until it next returns to user mode
    ... pid 31 (proc-signal) gets SIGUSR1: its handler at 0x401236 runs
    ... pid 32 (proc-signal) sends SIGINT to pid 31 (proc-signal); it ignores it: discarded
    ... pid 31 (proc-signal) sends SIGTERM to pid 32 (proc-signal); pending until it next returns to user mode
    ... pid 32 (proc-signal) gets SIGTERM: the default action terminates it

What to say: sending only marks the signal pending; the kernel acts on it when the
process next returns to user mode (OSTEP 6, limited direct execution).

## 5. How fast fork multiplies: `demo proc-fork-bomb-limited`

`procwatch -S /usr/demo/proc-fork-bomb-limited 3` doubles the tree one fork per key
(1, 2, 4, 8 processes). The demo stops at 6 generations (64 processes) and every process
exits after 300 ms; a real fork bomb fills the 256-process table (fork then fails with
EAGAIN).

## 6. FIFO and the convoy effect (OSTEP 7.3-7.4): `demo sched-convoy`

    # schedwatch -P fifo,rr -w 50 /usr/demo/sched-convoy
    ======== policy fifo ========
      A (pid 29) finished at 307 ms
      B (pid 30) finished at 338 ms
      C (pid 31) finished at 368 ms
    average turnaround 337 ms over 3 jobs (all arrived at 0 ms)
    Gantt chart (1 column = 10 ms; # ran most of it, + ran part of it)
    ms            0         100       200       300
    A A 29        +###############################
    B B 30                                       +###
    C C 31                                          +###
           pid   name         arrive  first   done   cpu  waited  runs  response  turnaround
    A      29    A                 8      9    316   307       0     1         1         308
    B      30    B                 8    316    346    30     307     1       308         338
    C      31    C                 9    346    376    30     337     1       337         367
    ======== policy rr ========
      B (pid 35) finished at 76 ms
      C (pid 36) finished at 78 ms
      A (pid 34) finished at 354 ms
    A      34    A                 5      6    361   305      51    31         1         356
    B      35    B                 6     18     81    24      51     3        12          75
    C      36    C                 6     26     86    25      55     3        20          80

(excerpt; the launcher process sched-convoy is also listed, marked `*` and left out of the
averages). What to say: under FIFO the short jobs B and C wait 300 ms behind A (the
"waited" column); round robin gives them the CPU within one or two time slices, at the
price of A's turnaround. `demo sched-convoy -r` (short jobs first) is SJF by hand. Step
through it decision by decision with `schedwatch -S /usr/demo/sched-convoy 100 10`: each
`s` shows one line with the ready queue after the decision.

## 7. CPU-bound and I/O-bound jobs (OSTEP 7.8, 8): `demo sched-cpu-io`

    # schedwatch -b -w 60 /usr/demo/sched-cpu-io 200 15        (under mlfq)
      io (pid 34) finished at 223 ms
      io: woke up 15 times, on average 2 ms late, at worst 11 ms late
      cpu (pid 33) finished at 279 ms
    c cpu 33           #++#### #+################+
    i io 34             + ++++ +++++ +++++ +

What to say: io computes 1 ms then waits 9 ms. Each time it wakes it should run soon. Run
`schedwatch -P fifo,rr,mlfq /usr/demo/sched-cpu-io` and compare the "late" lines: under
FIFO io waits until cpu finishes, under RR up to a time slice, under MLFQ hardly at all
(cpu has dropped to a lower level).

## 8. MLFQ (OSTEP 8): `demo sched-interactive` under `sched=mlfq`

    # narrate -k prio /usr/demo/sched-interactive 1200
    [  0.110] pid 22 (hog1) used up its time allotment at level 0 and moves down to level 1 (lower priority)
    [  0.120] pid 23 (hog2) used up its time allotment at level 0 and moves down to level 1 (lower priority)
    [  0.321] pid 23 (hog2) used up its time allotment at level 1 and moves down to level 2 (lower priority)
    [  0.344] pid 22 (hog1) used up its time allotment at level 1 and moves down to level 2 (lower priority)
    [  0.810] pid 22 (hog1) gets a priority boost: back up to level 0 (was 2)
    [  0.810] pid 23 (hog2) gets a priority boost: back up to level 0 (was 2)
    [  0.904] pid 22 (hog1) used up its time allotment at level 0 and moves down to level 1 (lower priority)

What to say: rule 4 (a job that uses its allotment moves down), rule 5 (the boost, once a
second), and the editor, which never appears: it never uses its 50 ms allotment between
two boosts, so it stays at level 0 and runs as soon as it wakes. `narrate -k run` under
mlfq shows every process with its level, and the ready queue in priority order.

## 9. Slow motion and steps in class

- `narrate -s 500 -k run,stop CMD`: half a second per scheduling event, time to read.
- `schedwatch -S CMD`: one decision per key; SPACE runs on, SPACE again pauses at once.
- Ctrl+C at any moment ends pacing and the command; the system goes on at once.
- While held, nothing watched runs (sleeps that expire meanwhile run after the release);
  the times shown leave the held time out, so the numbers stay the same as without pacing.

## Cost

With tracing off the system call path is unchanged; the scheduler paths gained a
predictable test or two. Measured with `tr_bench 200000` (kernel/tests/trace) under QEMU
`-icount shift=0`, where one guest instruction is one nanosecond, best of 5, three runs:

| | main (a0c9026) | this branch, tracing off |
|---|---|---|
| guest instructions per `getpid` round trip | 313 | 313 |
| total for 200,000 calls | 62,629,146 - 62,629,366 | 62,630,463 - 62,630,724 |

The ~1,300 extra instructions in 62.6 million come from the ~63 timer ticks during the
run (`sched_timer_tick` now tests `trace_pace` and `trace_on`), not from the calls.

## Tests

`kernel/tests/observe-sched/run.sh [BUILD_DIR]`: the host unit test of the sentences,
then in QEMU tr_pace (event sequences, blocking reasons, signals, orphans, step, slow,
pause, mode change, watchdog, the owner killed or exiting while held, permissions) and the
viewers and demos driven over the serial console, including stepping with typed keys and
Ctrl+C while held.
