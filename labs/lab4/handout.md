# Project 4: Scheduling

ECE 3600 Operating Systems. Follows lecture L04, *Scheduling: FIFO, SJF, STCF, RR*
(OSTEP chapter 7). The stretch part follows L05, *MLFQ* (chapter 8).

## Goals

- Write two real scheduling policies for a real kernel: FIFO and round robin.
- Measure turnaround and response time and compare them with the class worksheets.
- (Stretch) Implement the multi-level feedback queue with OSTEP's five rules.

## Background: mechanism and policy in kern36

kern36 separates the scheduler like OSTEP does. The **mechanism**
(`kernel/sched/sched.c`, nothing to change) saves and restores registers, switches
address spaces, runs the timer interrupt every 1 ms and puts processes to sleep. The
**policy** only decides who runs next. It is a table of callbacks
(`kernel/include/kernel/sched_policy.h`):

| Callback | Called when | A typical policy |
|---|---|---|
| `enqueue(p)` | p becomes runnable: new, or woken up | add p to the ready queue |
| `yielded(p)` | the running p gave up the CPU but can still run | add p to the queue |
| `preempted(p)` | the running p was stopped because `tick` returned 1 | add p to the queue |
| `blocked(p)` | the running p goes to sleep | nothing: p is not runnable |
| `pick_next()` | the CPU needs a process | **remove** the next process from the queue and return it (0: none; the idle thread runs) |
| `tick(running)` | every 1 ms timer tick | return 1 to preempt `running` |

The running process is never on the ready queue. You keep the queue with the helpers
`pq_push(&q, p)` (append at the tail) and `pq_pop(&q)` (remove the head, 0 if empty),
and per-process data in `sched_data(p)` (`slice_left`, `level`, ...). Callbacks run with
interrupts disabled; you need no locks.

kern36 boots with `sched=default`, a separate round robin that is not project code. Your
policies run only when you ask for them on the kernel command line, so a bug cannot stop
the system from booting:

    make run CMDLINE="sched=fifo"        (or sched=rr, sched=mlfq)

## Measuring: workload and schedviz

`workload` starts jobs and reads the kernel's scheduling trace (which process was on the
CPU in every millisecond). `schedviz` draws it. A job is
`NAME:RUN[@ARRIVE][,io=B/S][,yield=Y]`: RUN ms of CPU, arriving at ARRIVE ms, optionally
running B ms then sleeping S ms (an interactive job), or calling `sched_yield()` after
every Y ms.

```
# boot with:  make run CMDLINE="sched=fifo"
$ schedviz A:100 B:100 C:100
ms      0         50        100       150       200       250       300
A       ####################+
B                           ####################+
C                                               ####################+
cpu     AAAAAAAAAAAAAAAAAAAABBBBBBBBBBBBBBBBBBBBCCCCCCCCCCCCCCCCCCCC

job       arrive   first    done  response  turnaround
A              0       2     102         2         102
B              0     102     202       102         202
C              0     202     302       202         302
```
Response = first run - arrival; turnaround = completion - arrival (OSTEP 7.2, 7.6).
Try the worksheet examples from class: `A:100 B:10 C:10` (convoy), `A:100 B:10@10`.
`workload -p ...` also samples every job's priority (the stretch part).

## Part 1 (50 points): FIFO, `kernel/sched/policy_fifo.c`

Write `fifo_enqueue`, `fifo_yielded`, `fifo_pick_next` and `fifo_tick` (each has a
`TODO(lab 4)`). Jobs run in arrival order; a job runs until it finishes or blocks; a job
that wakes up goes to the back of the queue. FIFO never preempts.

## Part 2 (50 points): round robin, `kernel/sched/policy_rr.c`

Write `rr_enqueue`, `rr_yielded`, `rr_preempted`, `rr_pick_next` and `rr_tick`. Every
job runs for at most one time slice of `RR_SLICE_MS` = 10 ms, then goes to the back of the
queue if another job is ready. Pseudo-code for `rr_tick` (from the lecture):

```
slice_left = slice_left - 1                    one more ms used
if slice_left > 0: return 0                    keep running
slice_left = RR_SLICE_MS                       a new slice
return 1 if another job is ready, else 0       (do not switch to yourself)
```
A job that is queued (new, woken, yielded or preempted) always starts with a full slice.

## Testing and grading

`make grade PROJECT=4` boots kern36 three times (`sched=fifo`, `rr`, `mlfq`; in parallel,
about 20-30 s) and runs workloads. A policy whose `pick_next` returns nothing although a job
is queued (the starter code) could never run anything: the kernel notices that at boot,
says "sched: policy mlfq cannot run any process ...", and boots with the default policy
instead, so `make run CMDLINE="sched=mlfq"` still gives you a shell and the grader reports
that policy's tests as "not attempted" (one line each). Tests check the **order** of the
runs and response and turnaround times with generous margins (the emulator's timing
jitters by a few ms):

| Test | Points |
|---|---|
| FIFO: A, B, C run to completion in arrival order; turnaround about 100/200/300 | 20 |
| FIFO: convoy effect (`A:300 B:20 C:20`) | 10 |
| FIFO: a later arrival does not preempt | 10 |
| FIFO: a job that blocks goes to the back of the queue | 10 |
| RR: A, B, C alternate; response about 0/10/20; all finish near the end | 20 |
| RR: the slice is about 10 ms | 10 |
| RR: a late arrival runs within one round | 10 |
| RR: an interactive job is woken promptly next to a CPU hog | 10 |
| MLFQ stretch: 4 tests, 5 bonus points each | 20 |

If a boot "stopped making progress", your policy lost a process (a callback that gets a
runnable process must queue it) or `pick_next` returns 0 although the queue is not empty.

**Submit** `kernel/sched/policy_fifo.c` and `kernel/sched/policy_rr.c` (and
`policy_mlfq.c` for the stretch).

## Hints and common mistakes

- `pick_next` must **remove** the process (use `pq_pop`); returning `ready.head` without
  removing it corrupts the queue.
- A process given to `yielded` or `preempted` is still runnable: queue it, or it is lost
  forever (the test then times out).
- RR: reset `slice_left` when a job is queued, otherwise it starts its next turn with
  0 ms left (or a negative number).
- FIFO's `tick` is the easiest function of the project. Think about why.
- Compare `schedviz` charts for the same workload under `sched=fifo`, `rr` and `default`.

## Stretch (bonus 20): MLFQ, `kernel/sched/policy_mlfq.c`

Write `mlfq_pick_next`, `boost` and `mlfq_tick` with OSTEP's rules (they are quoted at
the top of the file): 3 queues, slices 10/20/40 ms, allotments 50/100 ms at levels 0/1
(Rule 4 counts **all** CPU time at a level, also when the job sleeps or yields before its
slice ends), boost every 1000 ms. `catch_up()` and `put()` are given: they handle new jobs
(Rule 3) and jobs that missed a boost while asleep. Tests (5 points each): a CPU hog sinks
from priority 0 to 2; a new job runs ahead of the demoted hog; an interactive job stays at
priority 0 and is woken within a few ms next to three hogs; the boost lifts the hog back
up every second. Watch it with `workload -p H:400 I:60,io=2/10 | schedviz`.
