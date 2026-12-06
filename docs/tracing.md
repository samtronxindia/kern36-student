# Kernel tracing: watching the CPU enter and leave ring 0

kern36 can record every moment the CPU switches from a user program into the kernel and
back: system calls, hardware interrupts, exceptions such as page faults, and the context
switches between them. Three programs use it:

| Program | What it shows |
|---|---|
| `strace CMD` | the system calls of one program, decoded: `open("/etc/motd", O_RDONLY) = 3` |
| `ktrace` | every entry into ring 0 and every exit, live, for one command or (root) the whole system |
| `dmesg` | the kernel's own log messages since boot |

The code: `kernel/trace/trace.c` (the recorder), `user/include/k36_trace.h` (the record format
and the system calls, one header shared by the kernel and user space), `user/lib/tracefmt.c`
(the decoder shared by strace and ktrace), `user/bin/{strace,ktrace,dmesg}.c`,
`kernel/lib/printk.c` (the log ring). Manual pages: strace(1), ktrace(1), dmesg(1),
k36_trace_ctl(2), k36_trace_read(2). Tests: `kernel/tests/trace/run.sh`.

Locks, condition variables, pipes, disk requests and the journal have their own viewers,
`lockwatch` and `iowatch`: see `observe-iosync.md`.

Contents: 1 ring 3 and ring 0 - 2 where the kernel records - 3 the record - 4 sessions
and the system calls - 5 concurrency - 6 demos for a lecture - 7 the cost when off -
8 dmesg - 9 debugging the kernel with gdb - 10 limits - 11 tests - 12 scheduling and
process events, pacing (round 2).

## 1. Ring 3 and ring 0 (OSTEP chapter 6, "limited direct execution")

On x86-64 the CPU itself knows whether it is running the kernel or a user program: the low two
bits of the CS register are the *current privilege level* (CPL). A user program runs at
CPL 3 ("ring 3"); it cannot execute privileged instructions (`hlt`, `mov %cr3`, `in`/`out`)
and cannot touch pages whose page-table entries lack the U bit. The kernel runs at CPL 0
("ring 0"). **All** kernel code runs at CPL 0: the scheduler, the file system and every
device driver alike. There is no separate "driver mode"; a driver is just kernel code.

Only three things move the CPU from ring 3 to ring 0, and in each case it is the CPU that
switches, jumping to an address the kernel chose in advance:

| Cause | The CPU ... | kern36 code |
|---|---|---|
| the `syscall` instruction | loads the kernel CS (CPL 0) from the STAR MSR, saves the user RIP in RCX and RFLAGS in R11, clears IF, jumps to the address in the LSTAR MSR | `arch_user_init` (kernel/arch/x86_64/usermode.c) writes STAR, LSTAR, FMASK; LSTAR = `syscall_entry` (uentry.S) |
| a hardware interrupt (timer, keyboard, disk) | looks up the vector in the IDT, switches to the kernel stack in TSS.RSP0, pushes SS, RSP, RFLAGS, CS, RIP, loads the gate's CS (CPL 0) | `cpu_init` (cpu.c) builds the IDT; the gates point to `isr_stub_table` (isr.S) |
| an exception (page fault, divide by zero, invalid opcode) | the same as an interrupt, plus an error code for some vectors; for a page fault CR2 holds the address | the same stubs; `user_exception` (kernel/proc/signal.c) handles faults from user mode |

`syscall_entry` does by hand what the interrupt hardware does (it switches to the process's
kernel stack and pushes the same five words), so all three paths leave the same
`struct interrupt_frame` (kernel/include/kernel/irq.h) on the kernel stack and reach C:
`syscall_c()` for system calls, `interrupt_dispatch()` for interrupts and exceptions. The
saved CS in the frame tells where the CPU came from: `frame->cs & 3` is 3 for user mode, 0
for kernel mode.

Going back, `ret_to_user` (uentry.S) restores the registers and executes `iretq`, which pops
RIP, CS, RFLAGS, RSP, SS: the CPL comes from the popped CS, so the CPU is back in ring 3.
kern36 uses `iretq` for system calls too, not `sysretq` (the comment at the top of
uentry.S explains why: SYSRET with a non-canonical RCX faults in ring 0 on the user stack).

An interrupt can also arrive while the CPU is already in ring 0, for example during a long
system call or while the idle thread waits in `hlt`. Then the gate keeps the CPL at 0 and
does not switch stacks: a **ring 0 -> ring 0** entry. ktrace shows exactly that:

    [   2.343680] idle(0)      ring0 -> ring0  irq      0x31 keyboard

## 2. Where the kernel records

| Event | Recorded in | When |
|---|---|---|
| SYSCALL_ENTER | `syscall_c` (usermode.c) -> `trace_sys_enter` | after the entry, before the call runs |
| SYSCALL_EXIT | `syscall_c` -> `trace_sys_exit` | the call returned; RAX is about to be set |
| IRQ, EXCEPTION | `interrupt_dispatch` (interrupt.c) -> `trace_intr_enter` | before the handler; CR2 is read first |
| IRET | `interrupt_dispatch` -> `trace_intr_exit` | the handler returned |
| CTXSW | `sched_switch` (kernel/sched/sched.c) -> `trace_switch` | just before `switch_context` |
| EXIT | `do_exit` (kernel/proc/proc.c) -> `trace_exit` | the process is about to be torn down |

Two more hooks keep the per-process flag right: `do_fork` (a child of a traced process is
traced with `K36TR_FOLLOW`) and `exec_commit` (kernel/proc/exec.c: a process that executes a
set-user-ID or set-group-ID program stops being traced unless root traces it).

The exit records are written when the handler (or system call) finishes. On the way back to
ring 3, `user_return_work` may still switch to another process (end of the time slice) or
deliver a signal; then the CTXSW record comes after the SYSCALL_EXIT/IRET record, and the
actual `iretq` happens when the process next runs.

## 3. The record

Every event is one `struct k36_trace_event` of 128 bytes (layout in
`user/include/k36_trace.h`, checked by `_Static_assert` in trace.c):

| Offset | Field | Meaning |
|---|---|---|
| 0 | `ts_ns` | nanoseconds since boot (`timer_ns()`) |
| 8 | `seq` | numbered from 0 at START, also for dropped events: a gap means records were lost |
| 12 | `kind` | 1 SYSCALL_ENTER, 2 SYSCALL_EXIT, 3 IRQ, 4 EXCEPTION, 5 IRET, 6 CTXSW, 7 EXIT |
| 14 | `cpl` | the privilege level the CPU was at *before* the event (3 or 0) |
| 15 | `flags` | 1 DATA (data[] valid), 2 TRUNC (longer than captured), 4 FAULT (bad pointer) |
| 16 | `pid`, `uid` | the process on the CPU (0 = the idle thread) and its real user ID |
| 24 | `comm[16]` | its name |
| 40 | `u` (88 bytes) | per kind, below |

- SYSCALL_ENTER: `u.sys.nr`, `args[6]` (RDI RSI RDX R10 R8 R9), and up to 32 bytes
  (`data[]`, `data_arg` = which argument) of a path name (open, stat, execve, openat, ...)
  or of the buffer write/pwrite64/sendto pass in. The tracer never has to read the traced
  process's memory itself.
- SYSCALL_EXIT: `u.ret.nr`, `ret` (>= 0 or -errno), `dur_ns` (entry to exit, sleeping
  included), and up to 32 bytes of what read/pread64/recvfrom/readlink/getcwd returned.
- IRQ, EXCEPTION: `u.intr.vector`, `error` (the CPU's error code), `rip`, `cr2` (page fault).
- IRET: `vector` and, in `error`, the CPL the CPU returns to.
- CTXSW: `to_pid`, `to_comm`, `from_state`: R (preempted or yielded), S (sleeps), Z (exited).
- EXIT: `status`, the wait(2) status word.
- Kinds 32-41 (mask bits `K36TR_M_VM` 0x0400, `K36TR_M_ALLOC` 0x0800): virtual memory, the
  kernel's side of page faults, address-space changes and physical frames; recorded by
  `kernel/mm/vm_trace.c`, shown by pagewatch(1); see docs/observe-vm.md. Producers outside
  trace.c use `trace_event_wanted/init/emit` (<kernel/trace.h>).

Which arguments are copied is a small table in `capture_rule()` (trace.c), by Linux
system call number. How to *print* each argument (fd, flags, string, pointer) is user-space
knowledge in `user/lib/tracefmt.c`; the system call **names** come from the kernel's own
X-macro `kernel/include/kernel/syscall_list.h`, included by tracefmt.c at build time. A call
added to that list (lab 3) is therefore named correctly by strace after `make fsimage`; a
number the list does not have prints as `syscall_1201(0x0, ...)`.

## 4. Sessions and the system calls

There is one tracing session at a time, owned by the process that started it (strace or
ktrace). The owner's own system calls, exceptions and exit are never recorded, so its
`k36_trace_read` calls cannot fill the buffer with records about themselves. In a process
with threads the session belongs to the thread that called START: it stops when that
thread ends (also when another thread's `exit` or `execve` ends it), as it does when a
single-threaded owner exits. Any thread of the owner's process may still drain the buffer
with `k36_trace_read`; STATUS reports the owner's process id.

    long k36_trace_ctl(int op, void *arg, long val);              /* 1300 */
    long k36_trace_read(struct k36_trace_event *buf, long max, long timeout_ms);  /* 1301 */

| op | |
|---|---|
| `K36TR_START` (1) | `arg` = `struct k36_trace_config { uint32_t mode, mask, flags; int32_t pid; }`; empties the buffer |
| `K36TR_STOP` (2) | ends the session; unread records stay readable by the owner |
| `K36TR_ATTACH` (3) | trace process `val` too |
| `K36TR_TRACEME` (4) | trace the caller from now on (strace's child, before `execve`) |
| `K36TR_STATUS` (5) | `arg` = `struct k36_trace_status` (active, mode, mask, owner, ntraced, pending, recorded, dropped) |
| `K36TR_MASK` (6) | `val` = new mask |

Modes: `K36TR_MODE_PROC` records processes marked as traced, `K36TR_MODE_SYSTEM` every
process (root only); in system-wide mode hardware interrupts are recorded whatever they
interrupt, the owner included, because a device does not interrupt on behalf of the process
that happens to run. The mark is the field `trace_gen` in `struct proc`: a process is traced
while it equals the session's generation number, so STOP (or a new START) un-traces every
process at once by incrementing the generation. The mask selects kinds
(`K36TR_M_SYSCALL`, `_IRQ`, `_EXCEPTION`, `_IRET`, `_CTXSW`, `_EXIT`) plus `K36TR_M_TIMER`,
which the 1000-per-second timer interrupt needs in addition to `_IRQ`/`_IRET`.

`k36_trace_read` copies up to `max` records, oldest first. With nothing waiting it returns
0 at once (`timeout_ms` 0), or sleeps up to `timeout_ms` (forever if negative).

**Permissions.** Root may trace anything. Another user may trace only processes whose real,
effective and saved user IDs all equal their effective user ID, may not trace kernel
threads, and may not trace system-wide (`EPERM`). A traced process that executes a
set-user-ID program stops being traced unless the session is root's: otherwise a user could
watch `passwd` read a password. `strace -p 1` as `student` fails with "Operation not
permitted"; `ktrace` without a command needs `sudo`.

How strace starts a command: START (PROC mode, mask SYSCALL+EXIT), `fork()`, the child
calls TRACEME (not itself recorded) and `execve(CMD)`, the parent reads records in a loop
with a 100 ms timeout and prints a line when a call returns. It stops when the child has
exited (and, with `-f`, no traced process is left) and the buffer is empty.

## 5. Concurrency

Records are written from system calls (process context), from interrupt handlers and from
inside `sched_switch` (interrupts off). Following the model at the top of
`kernel/include/kernel/proc.h` (one CPU; data shared with interrupt handlers is protected by
disabling interrupts), `emit()` claims a slot and copies the record with interrupts off:
nothing else can run on the one CPU meanwhile. The ring is a static array of 4096 records
(512 KiB) with head, tail and count.

- **Full buffer: drop and count.** Nothing ever waits for the tracer. When the buffer is
  full the record is dropped, `dropped` is incremented and its sequence number is skipped,
  so a reader sees exactly how many it lost and where. The traced program runs at full
  speed whatever the tracer does (unlike Linux ptrace, which stops the tracee).
- **Copying user memory** (path names, write buffers) happens in `trace_sys_enter`, in
  process context, before interrupts are disabled: `copy_from_user` may fault a page in.
- **Waking the reader.** `emit()` never wakes anybody: it runs inside `sched_switch`, where
  waking a process would re-enter the scheduler. Instead a timer-tick hook
  (`sched_tick_hook_register`, interrupt context, where waking is allowed) wakes the reader
  when the buffer is a quarter full or 20 ms after it went to sleep with something waiting;
  process exit and STOP wake it directly (process context). This also bounds how often the
  tracer runs, so watching the whole system does not drown in its own context switches.
- **Reading** takes 8 records at a time out of the ring with interrupts off, then copies
  them to user space with interrupts on (`copy_to_user` may fault).

## 6. Demos for a lecture

**A program's conversation with the kernel** (as root or student):

    $ strace hello
    execve("/bin/hello", 0x7fffffffedd0, 0x7fffffffede0) = 0
    ioctl(1, TCGETS, 0x7fffffffe710)        = 0
    Hello from kern36 user space!
    write(1, "Hello from kern36 user space!\n", 30) = 30
    exit_group(0)                           = ?
    +++ exited with 0 +++

Every line is one ring 3 -> ring 0 -> ring 3 round trip; `printf` became one `write`.
Failed calls show the error: `open("/no/such/file", O_RDONLY) = -1 ENOENT (No such file or
directory)`.

**What a shell pipeline is made of** (OSTEP chapter 5): `strace -f sh -c 'echo hi | wc -c'`
shows `pipe`, two `fork`s, `dup2(5, 1)` in the writer and `dup2(4, 0)` in the reader, the
`execve` of wc, its `read(0, "hi\n", 65536) = 3`, and the parent's `wait4`. `-c` turns any
of these into a table of counts and times.

**Demand paging** (OSTEP chapter 21): `ktrace -k fault memhog 1` prints one page fault per
page memhog touches:

    [   4.323872] memhog(29)   ring3 -> ring0  fault    #PF addr=0x7ffeffffb010 rip=0x4010fa (write, not present)

The address is CR2, `write, not present` is decoded from the error code (Intel SDM Vol. 3A
4.7). Full `ktrace` of the test program `tr_fault` (map 4 pages, touch them, sleep 20 ms):

    tr_fault(26) ring3 -> ring0  syscall  mmap(NULL, 0x4000, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0)
    tr_fault(26) ring0 -> ring3  return   0x7ffeffffb000  (mmap)
    tr_fault(26) ring3 -> ring0  fault    #PF addr=0x7ffeffffb000 rip=0x40108e (write, not present)
    tr_fault(26) ring0 -> ring3  iret     after #PF
    ... three more ...
    tr_fault(26) ring3 -> ring0  syscall  nanosleep(0x7fffffffed70, NULL)
    --                           switch   tr_fault(26) -> idle(0)  (tr_fault sleeps)
    tr_fault(26) ring0 -> ring3  return   0  (nanosleep)

mmap only reserved addresses; the memory arrives one page fault at a time. The sleeping
process gives the CPU to the idle thread (OSTEP chapter 7) and gets it back when its timer
expires.

**Interrupts** (as root): `sudo ktrace -k irq,switch -d 5` and type on the keyboard: each
key is two `irq 0x31 keyboard` lines (press and release), usually `ring0 -> ring0` because
the CPU was idling in the kernel. `sudo ktrace -c -d 3` prints per-second counts, including
the 1000 timer interrupts per second (vector 0xf0) that the line view hides unless `-t` is
given:

    [     1s] syscalls 0  faults 0  switches 150  exits 0  irqs 1000 (0xf0 timer 1000)
    [     2s] syscalls 0  faults 0  switches 199  exits 0  irqs 1000 (0xf0 timer 1000)

(an idle system: the switches are the network thread `netd`, which wakes every 10 ms, and
the idle thread; the first and last lines cover partial seconds).

## 7. The cost when tracing is off

`syscall_c` tests `trace_on` together with the test for the debugging call 1999 that it
already had, in one branch, and calls the out-of-line, cold `slow_syscall` only when either
is set. The common path of the compiled function (gcc 13, -O2) is

    mov    0x70(%rdi),%rdi          # nr = f->rax
    xor    %eax,%eax
    mov    trace_on(%rip),%edx
    cmp    $0x7cf,%rdi              # nr == 1999 ?
    sete   %al
    or     %edx,%eax
    jne    syscall_c.cold           # tracing on, or call 1999
    ... call syscall_dispatch ...

so the system call path still has exactly one conditional branch, as before; moving the
rare cases out of line even made its prologue shorter. `interrupt_dispatch`,
`sched_switch`, `do_fork`, `exec_commit` and `do_exit` each have one test of `trace_on`.
The event records cost something only while a session runs.

Measured with `kernel/tests/trace/tr_bench` (1,000,000 `getpid` calls, best of 5 rounds):

| | before tracing | with tracing, off | traced by strace |
|---|---|---|---|
| guest instructions per call (QEMU `-icount shift=0`) | 313 | 313 | - |
| ns per call, QEMU without KVM (median of 12 runs) | 404 | 466 | about 5000 |

The first row is exact: with `-icount shift=0` QEMU's clock advances one nanosecond per
guest instruction, so the benchmark counts the instructions of one `getpid` round trip
(user code, `syscall`, the kernel, `iretq`): unchanged. The second row is wall-clock time
under QEMU's software emulation on a shared build machine; runs vary by +-15 %, and the
difference comes from how QEMU emulates the slightly different code and data layout, not
from more work in the guest. Traced, a call costs two 128-byte records and two reads of
the clock (the LAPIC timer, slow to emulate); a tight loop under strace overflows the
buffer, so most of its records are dropped (and counted).

While measuring this we found that some processes made system calls 30 times slower than
others, under QEMU without KVM, in some boots. QEMU's trace event
`memory_notdirty_write_access` showed why: the top page of the process's kernel stack, into
which every system call pushes its frame, still held code bytes of a program that had used
the page before, and QEMU kept its translations of that code; while a page has
translations, every store into it goes through QEMU's self-modifying-code check.
`kstack_alloc` (kernel/mm/vm.c) now clears each kernel stack page when it allocates it,
which also keeps stale data out of uninitialised kernel variables.

## 8. dmesg: the kernel log

`kprintf` used to write only to the screen and the serial port. `kernel/lib/printk.c` now
also appends every byte to `klog[]`, a 128 KiB ring in `.bss` (so it works from the first
message, before the heap exists), inserting `[seconds.microseconds] ` at the start of each
line (0.000000 before the timer is calibrated). The screen and the serial port still get
exactly what was printed. `k36_kinfo(K36_KINFO_KLOG = 20, buf, cap)` returns a copy, oldest
line first (a partial first line is dropped once the ring has wrapped); `dmesg` prints it,
`dmesg -t` without the times. Any user may read it.

## 9. Debugging the kernel with gdb

Tracing answers "what happened, in what order"; a debugger answers "what is the state *right
now*". QEMU has a gdb server, and the kernel is linked at its run-time addresses, so gdb
understands it directly (docs/BUILDING.md section 7):

    make debug O=/tmp/k36          # terminal 1: QEMU stops before the first instruction
    gdb -ex 'file /tmp/k36/kernel.elf' -x labs/tools/kern36.gdb    # terminal 2
    (gdb) continue                 # runs to kmain (hardware breakpoint set by kern36.gdb)
    (gdb) hbreak syscall_c if f->rax == 59     # stop at the next execve
    (gdb) continue
    Breakpoint 2, syscall_c (f=0xffffe0000002ff50) at kernel/arch/x86_64/usermode.c:130
    (gdb) x/s f->rdi               # the path argument: user memory is mapped (CR3 is the process's)
    0x40d040:       "/bin/sh"
    (gdb) p cur_proc->name
    $1 = "init", '\000' <repeats 27 times>
    (gdb) p/x f->cs                # the CS saved at entry: RPL 3, the CPU came from ring 3
    $2 = 0x23
    (gdb) info registers cs         # the CS now: 0x8, the kernel code segment, CPL 0
    cs             0x8                 8
    (gdb) bt
    #0  syscall_c (...) at kernel/arch/x86_64/usermode.c:130
    #1  syscall_entry () at kernel/arch/x86_64/uentry.S:58

(this session was run as shown, with the build in /tmp/k36; with the default build
directory, `gdb -x labs/tools/kern36.gdb` is enough). Use `hbreak` (hardware breakpoints),
not `break`, for kernel code. The two complement each other: run `ktrace` or `strace` first
to see *which* call or fault misbehaves and in which process, then put a conditional
breakpoint there and inspect the frame, the process and its page tables. For example, the
first page fault from user mode:

    (gdb) hbreak user_exception if f->vector == 14
    (gdb) continue
    Breakpoint 2, user_exception (f=0xffffe0000001ff50) at kernel/proc/signal.c:250
    (gdb) p/x f->error_code        # 6 = write (bit 1) from user mode (bit 2), page not present
    $3 = 0x6
    (gdb) info registers cr2        # the address that faulted
    cr2            0x40b430            4240432

Tracing does not stop the system, so it also shows timing-dependent behaviour that
single-stepping would hide; the debugger shows everything about one moment.

## 10. Limits

- One session at a time (strace and ktrace share it): a second one gets `EBUSY`.
- 4096 records. strace and ktrace keep up with ordinary programs (the test suite's
  programs lose nothing), but a tight system call loop produces records faster than the
  tracer drains them: under QEMU, `strace` of 100,000 `getpid` calls lost about 80,000 of
  200,000 records. Lost records are counted and reported, never waited for.
- 32 bytes of each string or buffer; only one string argument per call (rename's second
  path is shown as a pointer); structures and argv are shown as pointers.
- No per-system-call filter in the kernel: `strace -e` filters in user space.
- Interrupts that arrive while interrupts are disabled are recorded when they are taken,
  not when the device raised them. Kernel threads (`netd`, `usbd`) appear only in
  system-wide mode. Timer interrupts are 1000 per second: ktrace hides them unless `-t`.
- The timestamps come from `timer_ns()`; under QEMU without KVM the guest clock can run
  slower than the wall clock.
- The printk ring keeps the last 128 KiB only, and has no levels.

## 11. Tests

`kernel/tests/trace/run.sh [BUILD_DIR]` (about 4 minutes): the host unit test of the
decoder (`kernel/tests/trace/host/`, built with the host compiler: flags, strings, errno
names, unknown numbers, truncation), then, in QEMU, driven over the serial console by
`run_trace_tests.py`: strace of a freestanding program with a known sequence of system calls
(order, arguments, return values, errno names, `syscall_1299`, exit status), `-e`, `-c`,
`-f` following a fork and its absence without `-f`, `-p`, the set-user-ID rule, the
permission rules as `student` (`tr_ctl perm`), buffer overflow with drops counted and no
hang (`tr_ctl overflow`), no events when tracing is off or nobody is traced (`tr_ctl off`),
the mask, `EBUSY`, ktrace showing a page fault, its iret, a context switch, keyboard and
timer interrupts and `-c`, and dmesg showing the boot log.

## 12. Scheduling and process events; pacing (slow motion and steps)

Round 2 added event kinds 16-31 (`K36TR_M_SCHED` 0x0100, `K36TR_M_PROC` 0x0200) and
k36_trace_ctl ops 7-12. The viewers built on them are narrate, schedwatch and procwatch
(docs/observing.md, docs/observe-sched.md); the layouts are in `user/include/k36_trace.h`.
For kinds 16-31 the header's pid/comm name the process the event is ABOUT, not
necessarily the one on the CPU.

| Kind | Recorded in | Union member: the main fields |
|---|---|---|
| 16 SCHED_READY | `sched_make_runnable` (sched.c) | `ready`: why (new, woken, timeout, signal), waker pid or interrupt vector, what it had waited for, how long, ready count |
| 17 SCHED_RUN | `sched_switch`, only when the POLICY's choice changes | `run`: policy name, previous pid, time waited, level, the first 12 waiting pids with levels (88 bytes) |
| 18 SCHED_STOP | `sched_preempt`, `sched_yield_cpu`, `sleep_until`, `sched_block_exit` | `stop`: why (preempted, yielded, blocked, exited), ran, CPU ms, and for a block what it waits for (K36TR_WAIT_*: sleep, child, pipe, terminal, lock, ...), the system call and the kind of descriptor |
| 19 SCHED_PRIO | timer tick: a scan, only for policies with levels (mlfq) | `prio`: old and new level, demote or boost |
| 22, 23 PACE_HOLD / RELEASE | trace.c | `hold`, `release`: why, how long, total held |
| 24-30 PROC_* | do_fork, exec_commit, do_exit (+ re-parenting), wait4, sig_post / force_sig, signal_deliver | `fork`, `exec`, `pexit`, `reap` (zombie time), `orphan`, `sig`, `sigact` |
| 31 PROC_THREAD | `sys_clone` (CLONE_THREAD), `thread_exit` of a thread whose process goes on (kernel/proc) | `thread`: created or ended, the process, the creator, threads now, the exit status |
| 8-10 FUTEX_WAIT / WOKE / WAKE (mask `K36TR_M_SYNC`) | `futex_wait`, `futex_wake`, `futex_requeue`, the clear-child-tid wake at thread exit (kernel/proc/thread.c) | `futex`: the word's address, the process, the value, waiters, threads woken or requeued, time asleep, result, the C library's hint (mutex, condition variable, semaphore, join) |

Threads: every thread is traced when its process is (a new thread inherits it at clone;
ATTACH and TRACEME mark the whole process). The header's pid of a thread's event is the
thread id; PROC_EXIT, EXIT (kind 7) and PROC_REAP describe the process and carry its pid.
SCHED_STOP of a thread asleep in `futex` says `K36TR_WAIT_FUTEX` (wait_arg = the word's
address). Kinds 8-10 are paced like any other kind (bits 8-10 of the `kinds` bitmap).

All hooks are in the scheduler MECHANISM and the process core, behind one test of
`trace_on`, never in a policy and never inside a `//LAB4` block: the events are the same
under every policy and in the students' tree, and show what was decided, not how. What a
blocked process waits for comes from `trace_wait_hint()` (mutex, condition variable),
the wait queue (a child: `child_wq`; none: a sleep), else the system call in its frame
and the descriptor's `file_ops` name (`pipe-r`, `tty`, `socket`). The "ready queue" is
the set of runnable processes that are neither running nor the tracer, ordered by level
and by the moment they joined it (`ready_seq`): for FIFO and RR exactly the queue order.
Durations in these events use the "scheduler clock" (`trace_sched_clock`: `timer_ns()`
minus held time).

**Pacing.** The owner picks kinds (`kinds` bitmap) and a mode with `K36TR_PACE`: SLOW holds
the system `delay_ms` after each paced event (delays add up, at most 10 s ahead), STEP
holds it until `K36TR_CONTINUE` (`val` = N lets N-1 more events pass), RUN only allows
`K36TR_PAUSE`. Holding cannot happen where the event is recorded (interrupts off, maybe in
an interrupt handler or inside `sched_switch`, where nothing may sleep). `emit()` only sets
`trace_held` and `need_resched`; the scheduler does the rest at SAFE POINTS:

- the process on the CPU reaches `user_return_work` (or `kernel_return_work` for a
  preemptible kernel thread), where it holds no kernel lock, and LENDS the CPU: it stays
  the policy's running process (`pol_cur` in sched.c) but does not run; the policy is not
  told anything;
- while held, `sched_switch` does not ask the policy: only the tracer and the idle thread
  run (the idle loop is the other safe point); processes that wake up (sleep timeouts,
  interrupts) go on a deferred list and are given to the policy, in order, at the release;
  `pol->tick` is not called for the tracer;
- the tracer (session owner) is scheduled OUTSIDE the policy whenever pacing is on: it is
  never queued, and a process it interrupts lends it the CPU, so the ready queues and time
  slices being watched are not disturbed by the watcher. It may run 10 ms at a time while
  not held, then the policy gets the CPU for 10 ms, so a busy tracer cannot starve others.
  The timer keeps ticking, interrupts (keyboard, serial, Ctrl+C) are handled as always.
  That includes the virtual consoles (docs/io.md section 6): keys reach the active
  console's line discipline and the switch keys (Alt+F1..F4, Alt+Left/Right) change the
  screen inside the keyboard interrupt, so a viewer on tty2 can step a program on tty1
  and the instructor can switch between the two while the system is held
  (kernel/tests/vt checks it).

It cannot hang the machine: a hold ends at CONTINUE, a mode change, STOP, the owner's exit
or death (`trace_exit` -> `session_stop` -> `pace_off`), when the owner has made no
k36_trace_ctl/read call for `watchdog_ms` (default 10 s; the viewers call at least every
200 ms while waiting for a key), and, for a session that is not root's, after 120 s.

**Time while held.** Wall-clock time goes on: `clock_gettime` counts held time, sleep
timers expire during a hold (their processes run after the release), the MLFQ boost
interval is wall-clock, so a boost may follow a long hold at once. CPU time does not
advance (nobody runs), and time slices are not used up. Events keep real timestamps;
`PACE_RELEASE` carries the total held time and viewers subtract it (`watch_time_ns`).

`K36TR_SETSCHED` (root, no session needed) switches the policy at run time
(`sched_set_policy`): the waiting processes move to the new policy's `enqueue` in the
order they joined; it refuses a policy whose `pick_next` returns nothing (the lab 4
starter code, the same check as at boot) and does not switch while the system is held.

Costs with tracing off: `sched_switch`, `sched_make_runnable`, `sleep_until`,
`sched_preempt`, `sched_yield_cpu`, `sched_timer_tick` gained one or two predictable
tests of `trace_on`/`trace_pace`; the system call path is unchanged (`tr_bench` under
`-icount shift=0`, docs/observe-sched.md "Cost").

Tests: `kernel/tests/observe-sched/run.sh` (tr_pace: exact event sequences, blocking
reasons, signals, orphans, step, slow, pause, mode, watchdog, owner killed or exiting while
held, permissions; the viewers and demos with keys typed at the console).

