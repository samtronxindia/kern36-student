# Processes, system calls and scheduling (milestone 3, process core)

Design notes for an operating-systems student. Vocabulary follows OSTEP. Files:

| Area | Files |
|---|---|
| user mode, syscall entry/exit, context switch | `kernel/arch/x86_64/uentry.S`, `usermode.c`, changes in `isr.S`, `interrupt.c`, `cpu.c`, `timer.c` |
| page-table walk (future lab) | `kernel/mm/pagewalk.c`, `kernel/include/kernel/pagewalk.h` |
| address spaces, VMAs, faults, COW, kernel stacks | `kernel/mm/vm.c`, `kernel/include/kernel/vm.h` |
| user memory access | `kernel/mm/uaccess.c` |
| VM observability: trace events of faults and address-space changes, K36_KINFO_VMSTAT | `kernel/mm/vm_trace.c`, `kernel/mm/vmstat.c` (docs/observe-vm.md) |
| processes, fork/exit/wait, PID 1 | `kernel/proc/proc.c` |
| exec, ELF loader, initial stack, `#!` | `kernel/proc/exec.c` |
| signals, user-mode exceptions | `kernel/proc/signal.c` |
| scheduler mechanism, sleep/wake, locks, kthreads | `kernel/sched/sched.c` |
| scheduling policies (future lab) | `kernel/sched/policy_rr.c`, `policy_fifo.c`, `policy_mlfq.c`, `kernel/include/kernel/sched_policy.h` |
| other system calls | `kernel/syscall/sys_mm.c`, `sys_time.c`, `sys_misc.c` |
| CPU time accounting (user/system/idle), load average | `kernel/proc/acct.c` (see "CPU time accounting") |
| credentials (milestone 4) | `kernel/proc/cred.c`; permission checks in `kernel/fs/perm.c` (docs/security.md) |
| internal header | `kernel/include/kernel/proc_internal.h` (`struct proc`) |
| tests | `kernel/tests/proc/` (`run.sh`), `kernel/sched/selftest.c` (`proctest=kthread`) |

Kernel command line: `init=/path` (PID 1; default `/sbin/init`, then `/bin/init`, then `/bin/sh`;
if none starts, the built-in kernel shell runs), `sched=default|rr|fifo|mlfq` (default `default`: a round robin in `policy_default.c` that is not lab code, see labs/lab4),
`proctest=kthread` (kernel-thread self-test, see Verification).

## Floating point and SSE

**User-space SSE/x87 is supported.** Programs may use x87, MMX and SSE through SSE4 freely
(compilers use SSE2 for `double`, `memcpy`, struct copies). At boot the kernel sets CR0.MP=1,
CR0.NE=1, CR0.EM=0, CR0.TS=0, CR4.OSFXSR=1 and CR4.OSXMMEXCPT=1. CR4.OSXSAVE stays 0, so CPUID
does not advertise AVX/XSAVE and the whole user state fits in one 512-byte FXSAVE area.

- Every process has a 16-byte-aligned 512-byte FXSAVE area in `struct proc` (first member).
- exec starts the program with a clean state: FNINIT state (FCW 0x037F, all tags empty),
  MXCSR 0x1F80 (all exceptions masked, round to nearest), all registers zero.
- fork copies the parent's live registers into the child.
- The context switch saves and restores the state eagerly (`fxsave64`/`fxrstor64` on every
  switch; no lazy CR0.TS trick).
- Signal delivery saves the interrupted FPU state into the signal frame on the user stack
  (the `fpstate` pointer of the Linux `sigcontext`, as Linux does), the handler starts with a
  clean state, and `rt_sigreturn` restores it (MXCSR is masked with MXCSR_MASK first, so a
  corrupted frame cannot make FXRSTOR fault in the kernel). A handler that uses SSE therefore
  cannot corrupt the interrupted code.
- Unmasked floating-point exceptions (#MF from x87, #XM from SSE) are delivered as SIGFPE.
- The kernel itself is compiled with `-mgeneral-regs-only` and never touches FPU/SSE
  registers, which is why no saving is needed on kernel entry.

Verified by `t_fpu`: two processes computing with doubles and holding patterns in all 16 XMM
registers, MXCSR and the x87 control word across yields and timer preemptions; fork
inheritance; clean state after exec; a signal handler that clobbers all XMM registers and
MXCSR; x87 #MF -> SIGFPE. QEMU's TCG never raises #XM (it does not implement SIMD exception
traps), so the SSE->SIGFPE path is code-reviewed only.

## The life of a system call

Example: `write(1, buf, 5)` from user mode. Linux x86-64 ABI: number in RAX, arguments in
RDI, RSI, RDX, R10, R8, R9; result in RAX; RCX and R11 are clobbered.

1. **User mode.** RAX=1, RDI=1, RSI=buf, RDX=5. RSP = user stack. The program executes `syscall`.
2. **The CPU** (no memory is touched): RCX <- RIP of the next instruction, R11 <- RFLAGS,
   RFLAGS &= ~FMASK (we clear IF, DF, TF, AC, NT: interrupts are now off), CS <- 0x08 and
   SS <- 0x10 (from MSR STAR), RIP <- MSR LSTAR = `syscall_entry`. **RSP is still the user
   stack**: the kernel must not use it.
3. **`syscall_entry` (uentry.S)**, running on the user stack with IF=0:
   - `syscall_user_rsp = RSP` (a global: one CPU and interrupts off, so this is safe);
   - `RSP = syscall_kstack_top`, the top of the current process's 32 KiB kernel stack (the
     scheduler updates this global and TSS.RSP0 together on every context switch, so the
     kernel stack is found without SWAPGS or per-CPU data);
   - push SS=0x1b, the user RSP, R11 (user RFLAGS), CS=0x23, RCX (user RIP), error code 0,
     "vector" 0x100, then RAX, RBX, RCX, RDX, RSI, RDI, RBP, R8-R15. The result is exactly the
     `struct interrupt_frame` an interrupt from user mode would have built:

     ```
     kstack_top ->  +--------------------+
                    | ss      (0x1b)     |  168
                    | rsp     (user)     |  160
                    | rflags  (= R11)    |  152
                    | cs      (0x23)     |  144
                    | rip     (= RCX)    |  136
                    | error code 0       |  128
                    | vector 0x100       |  120
                    | rax (syscall nr)   |  112
                    | rbx rcx rdx rsi    |
                    | rdi rbp r8 ... r14 |
     RSP, RDI ->    | r15                |    0   = struct interrupt_frame *
                    +--------------------+
     ```
   - `call syscall_c(frame)`.
4. **`syscall_c` (usermode.c)** enables interrupts (the system call runs interruptibly), calls
   `syscall_dispatch(rax, rdi, rsi, rdx, r10, r8, r9)` from the integrator's table, which
   binary-searches the X-macro table and calls `sys_write(...)`. The handler validates user
   pointers through `copy_from_user` and friends. The return value is stored in `frame->rax`.
   Interrupts are disabled again.
5. **`ret_to_user`** (shared by system calls, interrupts and exceptions from user mode) calls
   `user_return_work(frame)` with IF=0: if the time slice is over (`need_resched`) the process
   is preempted here (another process runs; we continue later from this exact point); pending
   signals are delivered (default action, or a handler frame is pushed and `frame->rip` is
   redirected). The frame's CS/SS are forced to the user selectors and RFLAGS is sanitised
   (IF=1, IOPL=0), so nothing a system call wrote into the frame (execve, rt_sigreturn) can
   return to ring 0.
6. Pop R15...RAX, skip vector and error code, **`iretq`**: RIP, CS, RFLAGS, RSP, SS come from
   the frame. Back in user mode with RAX = result, RCX = RIP and R11 = RFLAGS (as on Linux),
   all other registers unchanged. (We use IRETQ, not SYSRET: SYSRET with a non-canonical RCX
   faults in ring 0 with the user RSP, a classic kernel exploit; IRETQ has no such problem.
   A fault on the IRETQ itself is caught by `kernel_exception_fixup` and kills the process.)

Interrupts and exceptions from user mode take the same route: the CPU switches to TSS.RSP0
(same kernel-stack top), the stub in `isr.S` builds the same frame, `interrupt_dispatch` runs
the handler (and sends the EOI), and `isr_common` jumps to `ret_to_user` when the saved CS has
RPL 3. So **the user frame is always at the top of the process's kernel stack**
(`proc_uframe(p)`), which is how fork copies it and exec rewrites it.

## The user address space

```
0x0000000000000000  unmapped (first 64 KiB never mapped: NULL guard)
0x0000000000400000  program text / rodata / data / bss  (ELF PT_LOAD segments, ET_EXEC)
brk_start           heap (brk), grows up, at most 1 TiB
...                 mmap area: allocated top-down from USER_MMAP_TOP (4 GiB below the
                    stack top), above brk_start + 1 TiB; MAP_FIXED / free hints anywhere
0x00007ffefffff000  USER_MMAP_TOP
                    stack growth zone (RLIMIT_STACK, default 8 MiB) + guard page
0x00007ffffffdf000  initial stack VMA (128 KiB), grows down on demand
0x00007ffffffff000  USER_STACK_TOP: platform string, AT_RANDOM bytes, strings, auxv, argv
0x0000800000000000  USER_TOP; non-canonical hole; kernel half from 0xffff800000000000
```

- **Page tables.** One PML4 per process. Entries 256-511 (the kernel half) are copied from the
  kernel PML4; `vm_init` pre-allocates all 256 kernel PDPTs once so later kernel mappings are
  visible everywhere. User-half intermediate entries are P|W|U; the leaf decides (U, W, NX).
  The 4-level walk lives in `kernel/mm/pagewalk.c` (`pt_walk`, `pt_map`), nowhere else.
- **VMAs.** A sorted list of `struct vma {start, end, prot, flags}`: what the process may access.
  The page tables only say what is present. Max 1024 VMAs per process.
- **Page faults** (`vm_fault`): inside a VMA with the right permission -> demand-zero page,
  copy-on-write copy, or stack growth (a fault below the stack VMA within RLIMIT_STACK and not
  within one page of the next mapping down); otherwise SIGSEGV. `PROT_NONE` pages stay present
  but without PTE_U.
- **Kernel stacks**: 32 KiB each in their own region (0xffffe00000000000, 64 KiB slots), with an
  unmapped guard below each, so a kernel stack overflow is a clean #DF report, not corruption.
- **No overcommit beyond RAM**: an `mmap`/`brk` growth larger than the currently free physical
  memory fails with -ENOMEM. Memory is still allocated lazily, so several processes can
  together overcommit; a page fault that finds no free page kills the faulting process
  (`proc: pid N (x) out of memory at addr ..., killed`, SIGKILL) instead of panicking.

## fork

`fork` (and `vfork`, which is the same here) creates a child that shares nothing but the open
file descriptions:
1. `proc_alloc`: a table slot (max 288; at most 256 user processes, then -EAGAIN), a PID, a
   kernel stack.
2. `as_clone`: **copy-on-write**. The page tables of the user half are copied; every private
   writable PTE is made read-only in *both* processes and the page's reference count (one
   16-bit counter per physical page, `vm.c`) is incremented. The parent's TLB is flushed. A
   later write faults; `vm_fault` copies the page (or, if the count dropped back to 1, simply
   sets W again). `MAP_SHARED|MAP_ANONYMOUS` pages are populated at mmap time and carry the
   software PTE bit 9 (`PTE_SHARED`), so fork shares them writable.
3. `io_proc_fork` (descriptor table, cwd, umask: owned by the I/O subsystem).
4. Copy identity (pgid, sid, creds, name), FS/GS base, signal handlers and mask (not pending
   signals), rlimits, and the **live** FPU registers.
5. Copy the parent's `interrupt_frame` to the top of the child's kernel stack with RAX=0, and
   below it a fake `switch_context` frame whose return address is `user_entry_trampoline`.
   The first time the scheduler switches to the child, `switch_context` "returns" into the
   trampoline, which jumps to `ret_to_user`: the child continues after the `syscall`
   instruction with RAX = 0.

## exec

`execve(path, argv, envp)`: copy path and strings into the kernel (max 256 KiB total, 8192
strings, -E2BIG), open the file (`kfile_open`; directories and files without any x bit give
-EACCES). A file starting with `#!` is a script: the line is split into interpreter and *one*
optional argument (Linux semantics) and the interpreter is executed with argv =
`interp [arg] path argv[1..]`; the interpreter must be an ELF file (-ELOOP otherwise).

ELF checks: magic, ELF64, little endian, version, x86-64, `ET_EXEC` (PIE `ET_DYN` and
`PT_INTERP` are refused with a log line and -ENOEXEC), `e_phentsize`, at most 64 program
headers inside the file, every PT_LOAD with `filesz <= memsz <= 1 GiB`, vaddr >= 64 KiB, below
USER_MMAP_TOP, no overflow, `vaddr % 4096 == offset % 4096`, file range inside the file,
sorted and non-overlapping (sharing one boundary page is allowed), entry point inside an
executable segment.

The new image is built in a **new address space** while the old one stays loaded: file pages
are read straight into freshly allocated frames through the direct map (`vm_image_page`),
.bss beyond the last file page is demand-zero, the stack VMA is created (executable only if
`PT_GNU_STACK` asks for it or is missing, as on Linux) and the initial stack is written with
`vm_write`:

```
USER_STACK_TOP  "x86_64\0" (AT_PLATFORM), 16 random bytes (AT_RANDOM), the path (AT_EXECFN),
                argv strings, envp strings, padding to 16
                auxv: AT_PHDR AT_PHENT AT_PHNUM AT_PAGESZ AT_BASE AT_FLAGS AT_ENTRY AT_UID
                      AT_EUID AT_GID AT_EGID AT_PLATFORM AT_HWCAP AT_CLKTCK AT_SECURE
                      AT_RANDOM AT_EXECFN, AT_NULL
                NULL, envp[n-1] ... envp[0]
                NULL, argv[n-1] ... argv[0]
RSP ->          argc                                    (16-byte aligned)
```

Milestone 4: the file needs execute permission for the caller's class (`perm_check`, root:
any x bit) but not read permission, and every directory on the path needs search
permission. A set-user-ID / set-group-ID ELF changes the effective and saved ids at the
point of no return (`cred_exec`), and AT_UID/AT_EUID/AT_GID/AT_EGID/AT_SECURE in the auxiliary
vector describe the new credentials (AT_SECURE = 1 when effective != real). Set-ID bits of a
`#!` script are ignored (logged).

Any failure so far destroys the new address space and execve returns -errno to the
untouched caller. Then the **point of no return**: switch to the new address space, free the
old one, `io_proc_exec` (close FD_CLOEXEC), reset caught signals to SIG_DFL (ignored ones
stay ignored, mask and pending signals are kept), name = basename, FS/GS base 0, clean FPU,
and rewrite the user frame: RIP = entry, RSP = the new stack, all other registers 0, RFLAGS
0x202. Nothing after the point of no return can fail, so the "kill with SIGKILL if exec
fails half-way" case cannot occur in this design.

## exit and wait

`exit`/`exit_group` (identical: one thread per process): `io_proc_exit`, destroy the address
space (CR3 switches to the kernel tables first), give the children to init (PID 1; if any is
already a zombie, init is woken), store the wait status, become a ZOMBIE, send SIGCHLD to
the parent (default action: ignore), wake the parent's `child_wq`, switch away forever. The
zombie keeps only its `struct proc` and kernel stack; `wait4` frees them. If the parent has
SIGCHLD set to SIG_IGN (or SA_NOCLDWAIT) the child is freed immediately instead (POSIX).
Kernel threads and such children become DEAD and are freed by `sched_finish_switch`, i.e.
by the next process to run, because a process cannot free the stack it is running on.

`wait4(pid, status, options, rusage)`: pid > 0, -1, 0 (own group), < -1 (group -pid);
WNOHANG; Linux status encoding (`code << 8`, or the signal number for a kill; no core-dump
bit); `rusage` gets `ru_utime`/`ru_stime` of the child plus the children it waited for (the
rest is zero), and those times are added to the waiter's own children totals; -ECHILD without
matching children; -EINTR when a signal arrives.
If PID 1 exits, the kernel logs it, unmounts/syncs the root filesystem and powers off.

## CPU time accounting

`kernel/proc/acct.c` (added for `top` and `time`). On every timer tick (1000 Hz)
`sched_timer_tick()` calls `proc_account_tick(cur_proc)`, which charges the tick to:
the idle process -> idle time; a kernel thread -> system time; a user process -> user time if
the tick interrupted user code, system time if it interrupted the kernel (a system call or a
fault being handled). It tells the last two apart without the interrupt frame: an entry from
user mode always saves the user registers at the top of the process's kernel stack
(`proc_uframe(p)`), with `vector` = the hardware interrupt (32-255) if the timer itself
interrupted user mode, `SYSCALL_VECTOR` or an exception number if the process was already in
the kernel (the timer's own frame is then further down the stack). This is tick sampling,
like Linux without `CONFIG_VIRT_CPU_ACCOUNTING`: statistically right over many ticks, blind to
work shorter than a tick. Every 5 s it also folds the number of active processes (runnable,
or user processes in an uninterruptible sleep) into the 1/5/15-minute load averages with
Linux's fixed-point formula (`avenrun`, 11 fraction bits).

Where it shows: `struct proc` gained `uticks sticks cuticks csticks` (the last two: children
waited for); `wait4`'s `rusage`; `sysinfo` load averages; `k36_kinfo(K36_KINFO_CPUSTAT)`
(machine-wide user/system/idle milliseconds, load x 100, task counts) and
`k36_kinfo(K36_KINFO_PROCSTAT)` (per process: state R/S/D/I/Z, user and system milliseconds,
children's, RSS, VSZ), formats in `kernel/include/kernel/kinfo.h`. `cpu_ticks` and
`k36_procinfo` are unchanged.

## The context switch

`sched_switch()` (always entered with interrupts disabled):
1. ask the policy for the next process (`pick_next`), or the idle thread;
2. save the FPU state of `prev`; load `next`'s CR3 (its PML4; the kernel PML4 for kernel
   threads), set TSS.RSP0 and `syscall_kstack_top` to `next`'s kernel stack top, load its FS
   and GS base MSRs, restore its FPU state;
3. `switch_context(&prev->ctx_rsp, next->ctx_rsp)` (uentry.S): push RBP, RBX, R12-R15 on prev's
   kernel stack, save RSP, load next's RSP, pop next's six registers, `ret`. Caller-saved
   registers need no saving because `switch_context` is an ordinary function call for the C
   compiler. The user registers of both processes are already safe in their interrupt
   frames.
4. back in `next` (now `current`), `sched_finish_switch()` frees `prev` if it was DEAD.

Preemption happens only at safe points: on the way back to user mode (`user_return_work`),
or in the interrupt return path of a kernel thread created with `KTHREAD_PREEMPTIBLE`.

## Scheduler: mechanism vs. policy

`kernel/sched/sched.c` is the **mechanism**: process states, wait queues, sleeping and waking,
time-outs, the timer tick (CPU-time accounting, `need_resched`), the idle thread (the boot
thread, PID 0, `sti; hlt`), kernel threads, mutexes, condition variables, tick hooks. It
never decides who runs. The **policy** sits behind `struct sched_policy`
(`sched_policy.h`): `enqueue` (new or woken), `yielded`, `preempted`, `blocked`, `pick_next`,
`tick` (return 1 to preempt), `priority` (for ps). The running process is never on a ready
queue. A policy only sees `struct sched_data` (queue link, level, slice, allotment) through
`sched_data(p)` and the `pq_push`/`pq_pop` FIFO helpers, so a student can write a new policy
without reading the rest of the kernel. One tick = 1 ms.

- **RR** (`policy_rr.c`, `sched=rr`; the boot default `policy_default.c` is the same algorithm): one FIFO ready queue, 10 ms time slice; a job whose slice
  ends goes to the back if anyone else is ready.
- **FIFO** (`policy_fifo.c`): arrival order, no preemption; a job runs until it blocks or exits
  (convoy effect: a spinning process freezes all other processes).
- **MLFQ** (`policy_mlfq.c`): OSTEP rules 1-5 with 3 queues, time slices 10/20/40 ms,
  allotments 50/100/- ms (Rule 4 counts all CPU time at a level, so yielding early does not
  help), priority boost every 1000 ms (Rule 5); a woken higher-priority job preempts at the
  next tick (Rule 1). `priority` in `k36_procinfo` is the queue level (0 = highest).

A lab policy selected with `sched=` is checked once in `sched_init`
(`policy_can_pick`): one dummy process is queued and must come back from `pick_next`. If it
does not (the lab 4 starter code, or a policy that loses every job), the kernel prints
"sched: policy X cannot run any process ..." and boots with the default policy instead of
hanging before init; the lab 4 grader reports that boot's tests as not attempted.

Sleeping: `sleep_until(wq, interruptible, deadline)` is the single primitive behind
`wq_sleep`, `wq_sleep_timeout`, `sched_sleep_ms`, `nanosleep`, `pause` and `wait4`. Time-outs are
checked on the tick when the earliest deadline has passed (1 ms resolution: a sleep ends
0-1 ms late on an idle system; under RR, up to one time slice per CPU-bound process later).

## Signals

Linux numbers, `struct sigaction`/`sigcontext`/`ucontext`/`siginfo` layouts.
- `signal_send`, `signal_send_pgrp`, `kill` (pid > 0, 0, -1 = all but init and self, < -1;
  milestone 4: only root, or a sender whose real or effective uid equals the target's real
  or saved uid, may signal a process - EPERM otherwise; si_uid is the sender's real uid;
  the kernel's own signals are not checked),
  `tkill`, `tgkill`: set a bit in `sig_pending`, remember the sender, and wake the target if it
  sleeps interruptibly and the signal is not blocked. Ignored signals are discarded at once.
  Safe from interrupt handlers (the tty sends SIGINT this way).
- Delivery in `user_return_work`: lowest-numbered deliverable signal first. SIGKILL is
  unblockable and uncatchable (`rt_sigaction` on it -> -EINVAL).
- Default actions: terminate for most; ignore for SIGCHLD, SIGCONT, SIGURG, SIGWINCH and —
  because job-control stop is not implemented — SIGSTOP, SIGTSTP, SIGTTIN, SIGTTOU.
- Handlers: the kernel pushes the FXSAVE image (64-byte aligned) and then a Linux
  `rt_sigframe` {pretcode = sa_restorer, ucontext (all registers, RFLAGS, CS/SS, err, trapno,
  oldmask, cr2, fpstate pointer, signal mask), siginfo} below the 128-byte red zone, aligned so
  the handler starts as if called. RDI = signo, RSI = &siginfo, RDX = &ucontext. The mask
  becomes `mask | sa_mask | sig` (unless SA_NODEFER); SA_RESETHAND is honoured. The handler
  returns into `sa_restorer` (musl always provides one; without SA_RESTORER the return goes to
  address 0 and the process dies with SIGSEGV), which calls `rt_sigreturn`: registers, mask and
  FPU state come back from the frame; RIP/RSP must be user addresses (else the process is
  killed) and only the user-changeable RFLAGS bits are taken.
- A frame that cannot be written (bad user stack) kills the process with SIGSEGV.
- Blocking calls interrupted by a deliverable signal return -EINTR. **SA_RESTART is not
  implemented**: interrupted calls are never restarted (libc wrappers see EINTR).
- CPU exceptions in user mode: #PF -> SIGSEGV (after demand paging / COW / stack growth were
  tried; si_code SEGV_MAPERR or SEGV_ACCERR, si_addr = CR2), #GP / #OF / #BR / privileged
  instructions / int with a DPL-0 gate -> SIGSEGV, #UD -> SIGILL, #DE / #MF / #XM -> SIGFPE,
  #AC / #NP / #SS -> SIGBUS, #DB / #BP -> SIGTRAP. Like Linux `force_sig`, a blocked or ignored
  fault signal is unblocked and reset to the default action. A process killed by a fault
  signal is logged: `proc: pid 7 (t_exc) killed by SIGSEGV at rip 4010e4, addr 0`.
- Not implemented: sigaltstack, real-time signal queueing (each number pending at most once),
  core dumps, SIGSTOP/SIGCONT semantics, `rt_sigpending`, `rt_sigsuspend`, `sigtimedwait`.

## Kernel concurrency model (frozen, see `kernel/include/kernel/proc.h`)

One CPU. Kernel code running for a process is not preempted: it keeps the CPU until it
sleeps, yields or returns to user mode. Interrupt handlers may wake sleepers and send
signals but never sleep. Hence: data shared only between processes needs no lock unless the
code sleeps while the data is inconsistent (use `struct mutex`); data shared with interrupt
handlers (ready queues, wait queues, process states, pending signals) is protected with
`irq_save`/`irq_restore`. The standard sleeping pattern is documented in `sched.h`. Kernel
threads created with `KTHREAD_PREEMPTIBLE` may be preempted in kernel mode at any point where
interrupts are enabled, so they must use mutexes for everything they share.

**User memory** (`uaccess.c`): validate-before-touch. For each page of the range, the VMA is
checked and the page faulted in with the needed access (demand-zero, COW, stack growth); only
then is the memory copied through the process's own mapping. Since nothing can unmap it in
between (no kernel preemption, one CPU) the copy cannot fault, so no exception-fixup table
exists. CR0.WP is set, so a kernel write to a read-only page would fault: copy_to_user
therefore resolves write access first. **Consequence: a kernel-mode page fault on a user
address is a kernel bug and panics** — every subsystem must use `copy_*_user`.

## Other system calls (owner P)

`getpid gettid getppid getpgrp getpgid setpgid setsid getsid` (POSIX rules for setpgid:
self or a child, same session, not a session leader, target group in the same session),
credentials (milestone 4, `kernel/proc/cred.c`, rules in docs/security.md): `getuid geteuid
getgid getegid setuid setgid setreuid setregid setresuid setresgid getresuid getresgid
getgroups setgroups` with Linux semantics (real, effective, saved ids, 16 supplementary
groups, inherited by fork), `settimeofday`/`clock_settime` (root only; CLOCK_REALTIME),
`set_tid_address` (stored), `arch_prctl` (ARCH_SET/GET_FS/GS), `brk`, `mmap` (anonymous
private or shared, MAP_FIXED, MAP_FIXED_NOREPLACE, hints; file mappings -> -ENODEV),
`munmap`, `mprotect`, `madvise` (MADV_DONTNEED drops private anonymous pages; everything else
returns 0), `uname` ("kern36", node name from `sethostname`, "0.3", "x86_64"), `sethostname`
(170, root only, at most 64 bytes; `init` sets it from `/etc/hostname`), `sysinfo` (uptime,
total/free RAM, process count; load averages from `kernel/proc/acct.c`), `time`,
`gettimeofday`, `clock_gettime` (REALTIME = CMOS RTC at first
use + timer_ns via `vfs_now_ns`; MONOTONIC/RAW/COARSE/BOOTTIME = timer_ns; PROCESS/THREAD
CPUTIME = ticks), `nanosleep`, `clock_nanosleep` (relative and TIMER_ABSTIME), `sched_yield`,
`pause`, `getrlimit`/`prlimit64` (per-process values inherited across fork and exec; another
process's limits only for root or a caller with all the same ids, milestone 4;
RLIMIT_STACK is enforced at the next exec, the others are stored and reported only; defaults:
STACK 8 MiB soft, NPROC 256, NOFILE 32, rest unlimited), `getrandom` (RDRAND when the CPU has
it, else a splitmix64 generator seeded from the TSC and the RTC and stirred with the TSC on
every call — **not cryptographically secure**; QEMU's plain qemu64 CPU has no RDRAND, so
`make run` and `user/tools/k36serial.py` start it as `qemu64,+x2apic,+rdrand`), `reboot`
(magic numbers checked; RESTART via port 0xCF9, then the i8042, then a triple fault; POWER_OFF
via ACPI S5 using `\_S5` found by a byte-pattern search of the DSDT (no AML interpreter) and
PM1a/PM1b_CNT, enabling ACPI mode through SMI_CMD if needed, falling back to halt; HALT
stops the CPU; CAD_ON/OFF accepted; the root filesystem is unmounted or synced first, running
processes are not terminated), `k36_procinfo` (all processes except idle; `tty` is 1 for every
user process because the core does not know controlling terminals).

**Grading support** (`kernel/proc/watch.c`). `k36_watch` (1220, ABI in
`<kernel/uapi_labs.h>`) lets the lab grader's runner (`labs/tools/guest/k36run.c -w`) see
what a command and every process it starts did: `K36_WATCH_START` makes the caller the root
of a new watch session (inherited by fork, kept across exec); for each watched process
IMAGE (fork to exec, exec to exec, exec to exit) the kernel counts pipe/pipe2, fork/vfork
and dup/dup2/dup3/F_DUPFD calls and, when the image ends, appends one record (pid, the pid
that forked it, program, the program it exec'd, counts) to a 128-entry buffer that
`K36_WATCH_READ` copies out. The lab 2 tests use it to check that `pipe` and `tsh` call
pipe() and fork() themselves instead of running a shell. Cost: one field test in those few
system calls (`proc_watch_count`) and at fork/exec/exit; nothing in the dispatcher.
`struct proc` also carries `labflags` (inherited by fork, kept by exec): `PROC_LAB_PIPEBUF`
makes the pipes a process creates use the student's lab 6 buffer (`lab6test --pipebuf CMD`).

The temporary test-only system call 1999 `debug_puts` (enabled by `PROC_DEBUG_SYSCALL` in
`usermode.c`, not in the system call table) prints a string from user space; the tests only
fall back to it when `write(1)` fails. Remove the define once nothing needs it.

## Limits

| Limit | Value |
|---|---|
| process table | 288 slots; 256 user processes (fork -> -EAGAIN) |
| kernel stack | 32 KiB + guard page |
| argv+envp | 256 KiB, 8192 strings |
| ELF | ET_EXEC only, 64 program headers, 1 GiB per segment |
| stack | 128 KiB initially, grows to RLIMIT_STACK (8 MiB) |
| heap | 1 TiB above the end of the image |
| VMAs per process | 1024 |
| signals | 1-64, one pending instance each |
| PIDs | 1..32767, wrap around, skipping ids in use as pid/pgid/sid |

## Verification (QEMU 8.2 TCG + OVMF, q35)

`kernel/tests/proc/run.sh [policy] [memory] [tests...]` builds the kernel and the test
programs, stages an image with them in `/ptest`, boots with `init=/ptest/init_<policy>` (a
`#!/ptest/t_init <policy>` script) and greps the serial log; `t_init` runs each test as a
child, prints `PROCTEST PASS/FAIL name`, reaps orphans and powers off. All 16 tests pass with
`sched=rr` at 256 MiB, 512 MiB and 4 GiB, and the policy-specific subsets pass with `fifo` and
`mlfq`:

- `t_hello`: hello world through the system call path; register preservation across `syscall`
  (all but RAX/RCX/R11), RCX/R11 = RIP/RFLAGS, -ENOSYS, uname, bad pointers.
- `t_exc`: 27 kinds of hostile code (NULL, text write, kernel read/write/jump, non-canonical
  jump and read, hlt, cli, in, wrmsr, mov cr3, lgdt, ud2, divide by zero, idiv overflow,
  int3, int 0x80, stack overflow, NX stack and heap, forged rt_sigreturn frames, syscall with
  a garbage RSP, RSP=0) each kill only that process with the right signal.
- `t_fork`: depth-4 fork tree, status encoding, WNOHANG, ECHILD, zombies visible as 'Z',
  wait4 by pgid / own group, orphans adopted by PID 1, setsid/setpgid rules, vfork, 40
  concurrent children.
- `t_exec`: argv/envp/auxv contents and 16-byte stack alignment, pid kept, handlers reset /
  SIG_IGN kept, FS base and FPU reset, `#!` with an argument, ELOOP, ENOEXEC for garbage and a
  truncated ELF, ENOENT, EACCES (directory), EFAULT (bad path / argv), E2BIG, 160 KiB of args.
- `t_cow`: isolation in both directions for data, bss, heap, stack, private mmap; MAP_SHARED is
  shared; forking with 16 MiB touched costs < 2 MiB; writing 8 MiB copies >= 8 MiB; memory
  returns exactly.
- `t_mm`: brk grow/shrink/limits; mmap errors; MAP_FIXED replacement; hints; SIGSEGV after
  munmap, on write to PROT_READ and read of PROT_NONE; data survives mprotect; DONTNEED;
  64 MiB demand-zero costs nothing until touched; 2 MiB stack growth; at <= 600 MiB RAM a
  copy-on-write OOM kills the faulting child (`out of memory ... killed`) and the kernel lives.
- `t_signal`: handler + siginfo (sender pid, SI_USER), masks, nested delivery, callee-saved
  registers across a clobbering handler, SA_RESETHAND, SIGSEGV handler repairing the fault,
  default terminate/ignore, SIGKILL uncatchable, kill errors, group kill, SIGCHLD, EINTR from
  nanosleep (with remaining time), pause and wait4, handler with a broken stack.
- `t_sleep`: nanosleep of 1..250 ms never early and ~1 ms late (worst 1.1 ms), clock_nanosleep
  relative/absolute, realtime vs gettimeofday vs time, monotonic never backwards (20000
  reads), CPU-time clock (0 ms while sleeping, 100 ms while spinning), argument errors.
- `t_fpu`: see "Floating point and SSE".
- `t_preempt`: two pure spinning processes both progress in 10/10 50-ms windows with ~equal
  CPU time while a sleeper wakes at most one time slice late; both killed with SIGKILL.
- `t_sched`: FIFO trace `AAAA...BBBB...CCCC` (2 switches); RR trace interleaved (about 19
  switches for 60 steps); MLFQ: the CPU hog sits at priority 2 and the interactive job at 0
  (sampled), interactive wake-up lateness ~1.7 ms with the hog spinning.
- `t_forkleak`: 2000 fork+exit cycles (children dirty COW pages, mmap, brk) and 200
  fork+exec+exit cycles: free physical memory identical to the byte before and after.
- `t_bomb`: 254 children then -EAGAIN; all killed and reaped; a real exponential fork bomb in
  its own process group, killed with one `kill(-pgid, SIGKILL)`, orphans reaped by init, fork
  works again.
- `t_fuzz`: 40000 system calls with random numbers (0-335, 1000-1002) and hostile arguments
  (kernel, non-canonical, unmapped, edge-of-mapping, read-only pointers) in disposable children:
  no panic. Excluded calls: see the file header.
- `m_hello`, `m_proc` (musl-gcc -static): TLS via ARCH_SET_FS, set_tid_address, malloc (brk and
  mmap), stdio, printf of doubles, errno; fork/execve/waitpid, sigaction with musl's restorer,
  raise, sigprocmask, kill, nanosleep, setpgid, getrlimit.
- `proctest=kthread` (kernel/sched/selftest.c): tick hooks, mutex_trylock, wq_sleep_timeout,
  sched_sleep_ms, a mutex+condvar bounded buffer between two kernel threads, two
  KTHREAD_PREEMPTIBLE spinners that both progress while a sleeper still wakes (RR, MLFQ;
  skipped under FIFO, which never preempts). Run it on its own (`EXTRA_CMDLINE=proctest=kthread
  run.sh rr 512M t_hello`): its spinners deliberately delay other sleepers.
- With no init program on the disk, the kernel logs each attempt and the kernel shell runs.

## Unverified / known limitations

- Real hardware: everything above ran in QEMU TCG only. SSE #XM delivery is untested (TCG does
  not raise it). ACPI S5 power-off uses a DSDT byte-pattern search, fine for QEMU/OVMF but
  not guaranteed for every firmware; the laptop may need a real AML interpreter.
- One CPU only; the syscall stack-switch global and the static signal FXSAVE buffer would need
  per-CPU data on SMP.
- No threads (`clone` is not implemented; `vfork` is a plain fork, so musl's `posix_spawn` and
  `system()` fail with ENOSYS), no futexes (clear_child_tid is stored but never written), no
  file-backed mmap, no swap, no SA_RESTART, no job-control stop, no sigaltstack, no core dumps.
- `wait4` fills only the CPU times of `rusage`; there is no `getrusage` or `times`.
- PIDs are recycled after 32767 only, but a long-running system could in theory reuse a pid
  that a stale `kill` targets (as on Linux).
- The "no overcommit" rule is per request (an mmap/brk growth larger than currently free RAM is
  refused); several processes can still overcommit together, and the loser is killed at fault
  time.
- Kernel heap memory used for `struct proc` and VMAs is reused but never returned to the pmm
  (heap limitation from milestone 1), which is why leak checks warm up first.
- Test sources in `kernel/tests/proc/` are excluded from the kernel build by the top-level
  Makefile and, in addition, wrapped in `#ifndef KFS_KERNEL` (`kernel/tests/proc/wrap.sh`).
