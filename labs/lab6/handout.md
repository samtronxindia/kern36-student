# Project 6: Locks and condition variables

ECE 3600 Operating Systems. Follows lectures L15-L17, *Concurrency, Locks, Condition
Variables* (OSTEP chapters 26-30). It is the counter and the producer/consumer of lectures
L15 and L16 again, but inside a kernel, with the kernel's own threads, mutex and condition
variables, and at the end your buffer carries every pipe of the system.

## Goals

- See a race condition lose updates in a kernel, and fix it with a mutex (part 1).
- Implement the bounded buffer with one mutex and two condition variables, `while` not
  `if`, and understand signal versus broadcast (part 2).
- (Stretch) Complete the pipe contract (non-blocking mode, signals, atomic writes) and run
  real shell pipelines through your buffer.

## Background: the kern36 concurrency model in three sentences

1. There is one CPU, and ordinary kernel code is never preempted: it runs until it sleeps,
   yields or returns to user mode.
2. The kernel threads of this project are created `KTHREAD_PREEMPTIBLE`, so the timer can switch
   to another thread between any two instructions, exactly like pthreads on Linux.
3. So everything they share must be protected by a mutex, and waiting for a condition is
   done with a condition variable, which releases the mutex while asleep.

| pthreads (lectures L15-L16) | kern36 kernel (`kernel/include/kernel/sched.h`) |
|---|---|
| `pthread_mutex_t m` | `struct mutex m` (all zero = unlocked) |
| `pthread_mutex_lock(&m)` / `unlock` | `mutex_lock(&m)` / `mutex_unlock(&m)` |
| `pthread_cond_t c` | `struct condvar c` (all zero = valid) |
| `pthread_cond_wait(&c, &m)` | `cv_wait(&c, &m)`, or `cv_wait_intr(&c, &m)` which returns < 0 if a signal arrives |
| `pthread_cond_signal` / `broadcast` | `cv_signal(&c)` / `cv_broadcast(&c)` |
| `pthread_create(&t, 0, fn, arg)` | `kthread_create("name", fn, arg, KTHREAD_PREEMPTIBLE)` |

## Part 1: the counter (`lab6_counter_thread`)

Boot kern36, log in, run `lab6test counter`. Four threads each add 1 to `lab6_counter`
20000 times; the total is far below 80000. The update is written as three steps (read,
add, write) with `lab6_preempt_point()` between them: the test makes that point give the
CPU away now and then, so the race shows up on every run (without it, it shows only once
in a while, which is the nasty part of races). Protect the critical section with
`lab6_counter_lock` (OSTEP Figure 28.1) until `lab6test counter` passes. Then run
`lab6test counter-time` before and after your change (two threads, 10 million increments
each, timer preemption only). Copy the "your code" line from the run before and from the
run after into the comment at the end of `kernel/labs/lab6_sync.c`, with your answers to
Q1-Q4. The measurements and answers are graded by hand, not by `make grade`.

## Part 2: the bounded buffer (`lab6_bb_read`, `lab6_bb_write`)

A pipe is a bounded buffer of **bytes** (`kernel/ipc/bounded_buffer.h`): `bb->count` bytes
are stored in a ring of `bb->size`; `bb->not_empty` is the lecture's `fill` (readers wait
there), `bb->not_full` is `empty` (writers wait there). `bb_get()` and `bb_put()` copy the
bytes (the `buffer[...]` lines of OSTEP Figure 30.12); you write the synchronization. A
pipe adds two rules, both in the pseudo-code above each `TODO`:

- **end of file**: an empty buffer with no writer left (`bb->writers == 0`) reads 0;
- **broken pipe**: writing with no reader left (`bb->readers == 0`) fails with `-EPIPE`.

Every way out of the function must unlock the mutex (use one `out:` label). Waits use
`cv_wait`; the `nonblock` argument is for the stretch part (write `(void)nonblock;` until
then).

**`while`, not `if`.** When `cv_wait` returns, you hold the lock again, but between the
wake-up and that moment another thread may have taken the data (OSTEP 30.2, "Mesa
semantics"). The `steal` test builds exactly that interleaving, every time.

**signal or broadcast?** With one item size and the two condition variables, `cv_signal`
would work for the tests. A pipe uses `cv_broadcast` because writers can wait for
different amounts (with the stretch's atomic writes: a 4096-byte write and a 1-byte
write), and a single signal may wake the one that still cannot proceed while the other
keeps sleeping. Answer Q4.

## Running the tests

`lab6test` runs all graded core tests inside kern36; `lab6test steal` one of them.
Producers and consumers are preemptible kernel threads in many configurations (1x1, 4x1,
1x4, 8x8, a buffer of one record, bursts); every item must arrive exactly once and in order
per producer; no call may return with the lock held; the buffer must never over/underflow.
If nothing moves for a few seconds a watchdog reports who sleeps where and the likely
cause ("readers sleep on not_empty although the buffer holds data: ..."). From the host:
`make grade PROJECT=6` (about 15 s).

| Test | Points |
|---|---|
| `counter` (part 1) | 20 |
| `basic`: 1 producer x 1 consumer, buffer of 32 and 8 bytes | 15 |
| `many`: many producers/consumers, tiny buffers, bursts, injected preemption | 25 |
| `steal`: woken, but the data (or the room) is already gone | 20 |
| `close`: end of file, broken pipe, a 40000-byte write through a 16384-byte buffer | 20 |
| Stretch: `nonblock`, `eintr`, `atomic` (5 each), real pipes through your buffer (5) | 20 bonus |

**Submit** `kernel/labs/lab6_sync.c` (with your measurements and answers in it).

## Hints and common mistakes

- `if` instead of `while` around a wait.
- Waking the wrong side: after taking data, wake `not_full`; after adding, `not_empty`.
- `return` in the middle without `mutex_unlock` (classic in the EOF path, and in the
  stretch's EAGAIN and EINTR paths).
- Forgetting `bb->readers > 0` in the writer's wait loop: a writer to a pipe whose reader
  has gone waits forever instead of getting `-EPIPE`.
- Stretch: keeping `cv_wait` (it cannot be interrupted: `eintr` then reports that the call
  only returned when the test closed the other end); testing `nonblock` after waiting
  instead of before.

## Stretch (bonus 20): a real pipe, and your buffer behind every pipe

A real pipe promises three more things (`kernel/ipc/bounded_buffer.h`, POSIX `write(2)`).
The comment block "Stretch" in `lab6_sync.c` has the pseudo-code; each is a small change
to your two functions and has its own test:

- **(a) non-blocking** (`O_NONBLOCK`): in both wait loops, before waiting, return
  `-EAGAIN` if `nonblock` is set (`lab6test nonblock`);
- **(b) signals**: wait with `cv_wait_intr` instead of `cv_wait`; when it returns < 0 a
  signal arrived: return `-EINTR` (`lab6test eintr`). Without this, Ctrl-C cannot stop a
  process that waits on a pipe;
- **(c) atomic writes** (`PIPE_BUF`): a write of at most 4096 bytes goes in all at once,
  never mixed with another writer's bytes: wait until `bb_room_needed(total, written)`
  bytes are free instead of 1 (`lab6test atomic`). Your core part already passes the
  many-producer tests with 8-byte records: why, and why is that not enough for a pipe?

Then let every pipe use your buffer: `make run CMDLINE="pipebuf=lab"` makes `bb_read` and
`bb_write`, which every `pipe(2)` uses, call your functions. Try
`seq 1 20000 | sort -rn | head -n 1`, then `lab6pipe` (4 MiB through a pipe, EOF,
SIGPIPE, `O_NONBLOCK`, `EINTR`, 4 writers). Without rebooting, `lab6test --pipebuf CMD`
runs one command with your buffer behind the pipes it creates; that is what the grader
does (`lab6pipe`, three shell pipelines and the userland stress test), and only once
`close`, `nonblock`, `eintr` and `atomic` pass, because a pipe without them can hang real
programs.
Expect about an hour for the stretch.
