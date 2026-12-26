# kern36 map

A guide to where things are in the kern36 source and how the main paths through the kernel work. It names files and functions so you can open them and read the real code. It does not contain project solutions.

Function names are stable; if a name here is missing from your tree, `grep -rn NAME kernel/ user/` will find where it went.

Companion page: `docs/which-tool.md` (which viewer or command answers which question).

---

## 1. Five rules that explain most of the kernel

These are written at the top of `kernel/include/kernel/proc.h` (the "KERNEL CONCURRENCY MODEL" comment) and in `kernel/include/kernel/uaccess.h`. Most "why is there no lock here?" questions are answered by rules 1 to 3.

1. **One CPU.** There is no second core, so two pieces of kernel code never run at the same instant.
2. **Kernel code is not preempted.** Code running in the kernel for a process keeps the CPU until it sleeps (`wq_sleep`, `mutex_lock`, `cv_wait`), yields, or returns to user mode. The timer only preempts on the way back to user mode. The one exception is a kernel thread created with `KTHREAD_PREEMPTIBLE` (Project 6 uses these on purpose).
3. **Interrupt handlers are the only surprise.** Data shared with an interrupt handler is protected by turning interrupts off: `irq_save()` / `irq_restore()` in `kernel/include/kernel/io.h`. There are no spinlocks anywhere. Data shared only between processes needs a `struct mutex` only if the code can sleep while the data is half-updated.
4. **Never touch a user pointer directly.** Use `copy_from_user`, `copy_to_user`, `clear_user`, `strncpy_from_user` (`kernel/mm/uaccess.c`). A page fault in kernel mode on a user address is treated as a kernel bug and panics.
5. **Errors are negative errno values.** Kernel functions and system call handlers return `>= 0` or a negative Linux errno (`-EFAULT`, `-ESRCH`). The C library turns `-4095..-1` into `-1` plus `errno` (`user/libc/start.c: __sys_ret()`).

Other conventions: log with `kprintf("subsys: message\n")` (no floating point; output also goes to `dmesg`), stop with `panic(...)`, assert with `KASSERT(...)`. System calls use Linux x86-64 numbers and calling convention.

---

## 2. The source tree

| Directory | What is in it |
|---|---|
| `boot/` | The UEFI boot loader (`BOOTX64.EFI`), written from scratch. |
| `include/` | `bootinfo.h`: what the loader hands to the kernel. |
| `kernel/` | The kernel. Every `.c` and `.S` under it is built, except `kernel/tests/`. |
| `fs/k36fs/` | The K36FS file system as a portable library. The same code is compiled into the kernel and into the host tools (`mkfs.k36fs`, `fsck.k36fs`, `k36fs-debug`). |
| `user/` | Everything that runs in user mode: C library, shell, utilities, compiler, demos, man pages. |
| `labs/` | Projects 1 to 7 (`labs/labN/handout.md` and tests), `labs.mk`, the grader. Project N is `labs/labN`. |
| `prebuilt/` | Compiled objects whose source would give away a project answer (see section 3). |
| `rootfs/` | Files copied onto the system disk (`/etc/inittab`, `/etc/rc`, `/etc/passwd` ...). |
| `extras/`, `third_party/` | Optional packages (`sed`, `awk`, `make` ...) and imported code. |
| `tools/` | Host-side scripts for building disk images and packages. |
| `docs/` | Design notes per area; see section 14. |

### Inside `kernel/`

| Directory | What is in it |
|---|---|
| `arch/x86_64/` | CPU tables (`cpu.c`), interrupt stubs (`isr.S`), interrupt dispatch (`interrupt.c`), timer (`timer.c`), kernel entry (`entry.S`), system call entry, return to user and context switch (`uentry.S`), `syscall_c()` (`usermode.c`). |
| `syscall/` | The dispatch table (`table.c`), memory calls (`sys_mm.c`), time calls (`sys_time.c`), the Project 3 files (`sys_uptime.c` worked example, `sys_lab3.c`). |
| `proc/` | Processes: `proc.c` (table, fork, exit, wait), `exec.c`, `signal.c`, `thread.c` (clone, futex), `cred.c`. |
| `sched/` | `sched.c` is the scheduler mechanism (switching, sleeping, waking, mutex, condition variable). `policy_fifo.c`, `policy_rr.c`, `policy_mlfq.c` are the policies. |
| `mm/` | `pmm.c` (physical frames), `heap.c` (`kmalloc`), `vm.c` (address spaces, page faults, copy-on-write), `uaccess.c`. |
| `fs/` | `vfs.c` (mounts, path lookup), `fdtable.c`, `file.c`, `sys_fd.c`, `sys_path.c`, `perm.c` (every permission check), `k36fs_glue.c`, `fat/`. |
| `ipc/` | `pipe.c` and the bounded buffer interface. |
| `trace/` | The event ring buffer behind `strace`, `ktrace` and all the `*watch` viewers. |
| `labs/` | Project 5 and 6 kernel files (`lab5_paging.c`, `lab6_sync.c`) and their in-kernel tests. |
| `block/`, `drivers/`, `dev/`, `tty/`, `net/`, `acpi/` | Block layer, device drivers, `/dev`, consoles, networking, ACPI. |
| `include/kernel/` | All kernel headers. The comments at the top of `proc.h`, `sched.h`, `sched_policy.h`, `vm.h`, `uaccess.h` are the best short documentation in the tree. |

### Inside `user/`

| Directory | What is in it |
|---|---|
| `libc/` | The C library. `sys.c` has one wrapper per system call; `malloc.c`, `pthread.c`, `semaphore.c` are worth reading. |
| `bin/`, `sbin/` | Utilities. `sbin/init.c` is PID 1. |
| `sh/` | The shell, `/bin/sh`. |
| `labs/` | Project programs (`bits`, `pipe`, `tsh`, `getprocname`, `vtop`, `ptdump`, `lab5test`, `lab6test` ...). Installed in `/bin`. |
| `demo/` | The demo programs, installed in `/usr/demo`. |
| `cc/` | kern36's own C compiler, assembler and linker. |
| `man/` | Manual pages. |

---

## 3. What you write, and what is prebuilt

| Project | You edit | What it touches |
|---|---|---|
| 1 Hello, kern36 | `user/labs/bits.c`, `labs/lab1/answers.txt` | A user program and a tour. |
| 2 Processes and pipes | `user/labs/pipe.c` (stretch: `user/labs/tsh.c`) | User space only: fork, pipe, dup2, exec, wait. |
| 3 A system call | `kernel/include/kernel/syscall_list.h`, `kernel/syscall/sys_lab3.c` | The system call path (section 5). |
| 4 Scheduling | `kernel/sched/policy_fifo.c`, `policy_rr.c` (stretch: `policy_mlfq.c`) | Policy callbacks only; the mechanism in `sched.c` is not changed (section 8). |
| 5 Paging | `kernel/labs/lab5_paging.c` | Your own page-table walk and map, tested against the kernel's (section 9). |
| 6 Locks and condition variables | `kernel/labs/lab6_sync.c` | Code that uses the kernel's mutex and condition variable (section 10). |
| 7 Journaling (optional) | `labs/lab7/recover.c` | Host-only journal recovery (section 11). |

Each of those files carries the contract for every function you write, in the comment above it. Read those comments and the handout first.

**Prebuilt objects.** These files have no source in your tree; only a compiled object in `prebuilt/` (listed in `prebuilt/README`). That is on purpose, and it means you cannot read them:

| Object | What it provides |
|---|---|
| `kernel/sched/policy_default.o` | The boot-default scheduling policy. |
| `kernel/mm/pagewalk.o` | `pt_walk()`, `pt_map()`: the kernel's own page-table walk. |
| `kernel/mm/vmm.o` | Kernel-half mappings (`vmm_map_page()` and friends). |
| `kernel/labs/lab5_ref.o` | The reference translation used by `vtop`, `ptdump`, `pagewatch -w`, and the kernel's demand-zero handler. |
| `kernel/ipc/bounded_buffer.o` | The pipe's bounded buffer (`bb_read`, `bb_write`). |
| `fs/k36fs/journal_recover.o` | Journal recovery at mount. |

The headers for all of these are present (`pagewalk.h`, `bounded_buffer.h` ...) and state what each function promises.

---

## 4. Boot, from firmware to your shell

1. The firmware runs `BOOTX64.EFI`. `boot/main.c: efi_main()` loads `kernel.elf`, reads the optional command line from `kern36.cfg` (what `make run CMDLINE="..."` writes), builds the first page tables, and jumps to the kernel.
2. `kernel/arch/x86_64/entry.S: kernel_entry` switches to the kernel's own stack and calls `kmain()`.
3. `kernel/main.c: kmain()` initializes, in order: serial and console, CPU tables (`cpu_init()`: GDT, TSS, IDT), physical memory (`pmm_init()`), kernel mappings, the kernel heap (`heap_init()`), ACPI, the interrupt controller and timer, then interrupts on; PCI, keyboard, disks, USB, network; the VFS and the root file system. It is a readable list of what a kernel needs before it can run a program.
4. `kernel/proc/proc.c: userspace_start()` reads `init=` and `sched=` from the command line, sets up system calls (`arch_user_init()`) and the scheduler (`sched_init()`), and starts the first process with `start_init()`. It tries, in order: the `init=` value, `/sbin/init`, `/bin/init`, `/bin/sh`.
5. The boot thread then becomes the **idle thread** (pid 0): `sched_start()` loops "switch to whoever is ready, otherwise halt until the next interrupt".
6. `/sbin/init` (`user/sbin/init.c`) reads `/etc/inittab`, runs `/bin/sh /etc/rc` (mounts `/boot` and `/home`, starts the network), and keeps a `/bin/login` running on each of the four consoles. `login` checks the password and `exec`s your shell.

If no init program can be started, `kmain()` falls back to a small shell built into the kernel (`kernel/shell.c`, prompt `kern36:/dir>`). If you see that prompt, your disk image has no usable `/sbin/init`: run `make fsimage`.

---

## 5. The life of one system call

Follow `write(1, "hi\n", 3)` from a user program. Project 3 walks this exact path.

**User side**
1. `user/libc/sys.c: write()` calls `__sc3(SYS_write, fd, buf, n)`. The numbers are in `user/include/sys/syscall.h` (kern36's own calls: `user/include/k36_labs.h`).
2. `user/libc/internal.h: __sc6()` puts the number in RAX and the arguments in RDI, RSI, RDX, R10, R8, R9, then executes the `syscall` instruction.

**Entering the kernel**
3. The CPU jumps to `kernel/arch/x86_64/uentry.S: syscall_entry` (the address was stored in an MSR by `usermode.c: arch_user_init()`). The CPU does not switch stacks on `syscall`, so the first thing the entry code does is load this process's kernel stack. It then pushes all registers, building the same `struct interrupt_frame` an interrupt would.
4. `usermode.c: syscall_c()` turns interrupts on and calls `syscall_dispatch()`.

**Dispatch**
5. `kernel/syscall/table.c: syscall_dispatch()` looks the number up (binary search) in a table generated from `kernel/include/kernel/syscall_list.h`. That header is one `SYSCALL(number, name, owner)` line per call, kept sorted by number. An unknown number returns `-ENOSYS`.
6. The handler runs: `kernel/fs/sys_fd.c: sys_write()`. Every handler has the form `long sys_NAME(long, long, long, long, long, long)`.

**The handler and user memory**
7. `sys_write()` finds the open file for the descriptor (`fd_get()`), then calls the file's `write` operation: a regular file, a terminal (`kernel/tty/tty.c: tty_write()`) or a pipe.
8. The user's buffer is only ever read through `copy_from_user()`. `kernel/mm/uaccess.c` checks first and copies second: it rejects any address at or above `USER_TOP` (so a user cannot name kernel memory), then makes sure every page is present with the right permission (resolving a page fault if needed), and only then copies. A bad pointer gives `-EFAULT`.

**Going back**
9. `syscall_c()` stores the result in the saved RAX and falls into `uentry.S: ret_to_user`. This calls `usermode.c: user_return_work()`, which is where **preemption and signal delivery happen**: if the timer asked for a reschedule, switch now; if a signal is pending, deliver it now.
10. `iretq` returns to user mode. `__sys_ret()` converts a negative result into `-1` and `errno`.

Interrupts and exceptions from user mode return through the same `ret_to_user`, so there is exactly one place where the kernel decides "who runs next" before going back to a user program.

**Adding a system call** touches five places, listed in the comment at the top of `kernel/syscall/sys_uptime.c` (a complete, working example): the line in `syscall_list.h`, the handler, the C library wrapper, the user header, and a program that calls it. For Project 3 the wrapper, header and test programs already exist.

---

## 6. Interrupts and the timer

- `cpu.c: cpu_init()` builds the IDT: 256 entries pointing at 256 small stubs in `isr.S`. Each stub pushes its vector number and jumps to `isr_common`, which saves the registers and calls `interrupt.c: interrupt_dispatch()`.
- Vectors below 32 are CPU exceptions. From user mode they go to `kernel/proc/signal.c: user_exception()`: a page fault is first offered to `vm_fault()`; anything unresolved becomes a signal (SIGSEGV, SIGFPE, SIGILL ...). From kernel mode an exception prints a register dump and panics.
- Device interrupts call the handler registered with `irq_install()`.
- The timer fires 1000 times a second (`TIMER_HZ`). `timer.c: tick_irq()` calls `sched.c: sched_timer_tick()`, which charges the tick to the running process, asks the policy's `tick()` whether the slice is over, and wakes sleepers whose timeout passed. **The tick never switches processes itself.** It only sets `need_resched`; the switch happens in `user_return_work()` (rule 2).

---

## 7. Processes and threads

**The structure.** `struct proc` in `kernel/include/kernel/proc_internal.h`. There is one per thread. The table is `proc_table[]` in `proc.c` (288 slots, at most 256 user processes and threads). The running one is `cur_proc`.

**States** (`enum proc_state`): `P_EMBRYO` (being created), `P_RUNNABLE` (running or ready; there is no separate "running" state), `P_SLEEPING` (on a wait queue), `P_ZOMBIE` (exited, waiting for the parent's `wait`), `P_DEAD` (exited, nobody will wait; freed at the next switch).

**fork**: `proc.c: sys_fork()` → `fork_common()`. A new `struct proc` and kernel stack; a copy-on-write copy of the address space (`as_clone()`, section 9); the descriptor table copied so both share the same open files; the parent's saved registers copied with the child's return value set to 0; then the child is made runnable.

**exec**: `exec.c: sys_execve()` → `exec_depth()` → `exec_commit()`. The new program is loaded into a brand-new address space while the old one is still intact, so any error leaves the caller untouched. `exec_commit()` is the point of no return: swap address spaces, close close-on-exec descriptors, reset caught signals, set the entry point and stack. Only static executables are supported.

**exit**: `proc.c: do_exit()` → `thread_exit()`. Releases the address space and files, hands any children to init (pid 1), becomes a zombie, sends SIGCHLD to the parent and wakes it.

**wait**: `proc.c: sys_wait4()`. Looks for a zombie child, copies its status out and frees it; otherwise sleeps on the caller's `child_wq`. After a signal it looks once more before it returns `-EINTR`.

**Signals**: `signal.c`. Sending only sets a pending bit (`sig_post()`). Delivery happens in the target itself on its way back to user mode (`signal_deliver()`, called from `user_return_work()`). Not supported: stopping and continuing a process (Ctrl+Z), `SA_RESTART`, core dumps.

**Threads**: `thread.c: sys_clone()`. A thread is a `struct proc` that shares its address space and files with the others in its group; `getpid()` returns the group id (`tgid`), `gettid()` the thread's own. `sys_futex()` in the same file is the one kernel service pthread mutexes, condition variables and semaphores are built on (section 10).

**Kernel threads**: `sched.c: kthread_create()`. Examples: `netd`, `usbd`.

---

## 8. Scheduling

**Mechanism and policy are separate.** `kernel/sched/sched.c` does the switching, sleeping and waking and never decides who runs. A policy is a table of callbacks, `struct sched_policy` in `kernel/include/kernel/sched_policy.h`: `enqueue`, `yielded`, `preempted`, `blocked`, `pick_next`, `tick`, `priority`. The comment above that struct states the rules every policy must keep (for example: the running process is never on a ready queue; `pick_next` removes what it returns). Read it before Project 4.

**When the mechanism calls the policy**

| Event | Mechanism function | Policy callback |
|---|---|---|
| A process becomes ready (new, or woken) | `sched_make_runnable()` | `enqueue` |
| Every timer tick (1 ms) | `sched_timer_tick()` | `tick` (returns 1 to ask for a switch) |
| The slice ended and it is safe to switch | `sched_preempt()` | `preempted`, then `pick_next` |
| The process blocks | `sleep_until()` | `blocked`, then `pick_next` |
| The process calls `sched_yield()` | `sched_yield_cpu()` | `yielded`, then `pick_next` |
| The process exits | `sched_block_exit()` | `pick_next` |

A woken process does not preempt the running one immediately; it waits until the policy's `tick()` asks for a switch.

**The context switch**: `sched.c: sched_switch()`. Ask the policy for the next process (the idle thread if there is none); save the floating-point state; switch address space (`as_switch()` loads CR3 only if it differs, so threads of one process switch without it); point the CPU at the next kernel stack; then `uentry.S: switch_context`, which saves six callee-saved registers and the stack pointer, loads the other process's, and returns into it. The user registers are not saved here: they are already in the interrupt frame at the top of each kernel stack.

**Policies** (chosen with `sched=NAME` on the kernel command line; root can switch while running with `schedwatch -P`):

| Name | File | Constants |
|---|---|---|
| `default` | prebuilt | Used unless you ask for another. |
| `fifo` | `policy_fifo.c` | No time slices. |
| `rr` | `policy_rr.c` | `RR_SLICE_MS` = 10 ms. |
| `mlfq` | `policy_mlfq.c` | 3 levels; slices 10 / 20 / 40 ms; allotments 50 / 100 ms (the bottom level keeps a job until the boost); boost every 1000 ms. |

At boot the kernel tests a non-default policy by giving it one dummy process and asking for it back. If that fails it prints `sched: policy X cannot run any process ... Using default instead.` That message with the starter code is expected.

Ready queues are `struct proc_queue` with `pq_push()` and `pq_pop()` in `sched.c`.

---

## 9. Memory

### Physical frames
`kernel/mm/pmm.c`: a bitmap, one bit per 4 KiB frame. `pmm_alloc_page()` returns a physical address; `pmm_free_page()` panics on a double free. Reference counts for shared frames are kept separately in `vm.c` (`page_ref_inc()`, `page_ref_dec()`, `page_ref_get()`).

The kernel's own `kmalloc()` / `kfree()` are in `kernel/mm/heap.c` (first fit with boundary tags).

### The layout of a user address space
Constants are in `kernel/include/kernel/vm.h`. Nothing is randomized, so addresses are the same on every run.

| What | Where |
|---|---|
| Nothing (NULL guard) | below `0x10000` |
| Program code and data | from `0x400000` |
| Heap (`brk`) | from the end of the program, growing up |
| `mmap` regions | handed out top-down below `0x7ffefffff000` |
| Stack | top at `0x7ffffffff000`; starts at 128 KiB, grows down on demand to 8 MiB |
| End of user addresses | `USER_TOP` = `0x0000800000000000` |

The upper half belongs to the kernel and is the same in every process. It includes a **direct map** of all physical memory starting at `0xffff800000000000`: physical address `p` is readable in the kernel at `phys_to_virt(p)`. This is how the kernel reads and writes page tables and frames.

### Regions
An address space is `struct addr_space`; it holds the physical address of the top-level page table and a sorted list of `struct vma` regions (start, end, protection, flags such as `VMA_STACK`, `VMA_HEAP`, `VMA_SHARED`). Functions in `vm.c`: `vm_find()`, `vm_map()`, `vm_unmap()`, `vm_protect()`, `vm_brk()`. `pmap PID` prints this list.

A region is a promise, not memory. Pages arrive later, one page fault at a time.

### Page tables
Four levels, 512 entries each: PML4 → PDPT → PD → PT. The entry bits are in `kernel/include/kernel/pagewalk.h`: `PTE_P` (present), `PTE_W` (writable), `PTE_U` (user), `PTE_PS` (large page), `PTE_NX` (no execute), `PTE_ADDR` (the frame address mask). The kernel's walk (`pt_walk()`, `pt_map()`) is prebuilt; in Project 5 you write your own in `kernel/labs/lab5_paging.c` against the interface in `kernel/include/kernel/lab5.h`. `vtop` and `pagewatch -w` show the kernel's answer for any address.

### The page-fault path
CPU exception 14 → `signal.c: user_exception()` → `vm.c: vm_fault()` → `vm_fault_core()`, which decides in this order:

1. Address at or above `USER_TOP`: fail.
2. Find the region (`vm_find()`). If none, see whether this is the stack growing (`stack_grow()`).
3. Still no region: fail. The process gets SIGSEGV.
4. The region does not allow this access (write to read-only, execute of non-executable): fail, SIGSEGV.
5. The page is not present: **demand-zero**. A fresh zeroed frame is mapped.
6. A write to a present, read-only page: **copy-on-write**.
7. Otherwise the entry was already fine (a stale TLB entry): flush it and return.

If there is no free frame, the process is killed (there is no swap).

### fork and copy-on-write
`vm.c: as_clone()`. The child gets its own page tables, but every leaf points at the parent's frames; each frame's reference count goes up, and writable private pages are made read-only in both parent and child. On a write fault, `vm_fault_core()` looks at the count: if someone else still shares the frame, copy it to a new frame; if the count is back to 1, just make the page writable again. There is no special "COW bit": a copy-on-write page is simply present, read-only, in a writable region.

### Memory system calls
`kernel/syscall/sys_mm.c`: `sys_brk()`, `sys_mmap()` (anonymous memory only; mapping a file returns `-ENODEV`), `sys_munmap()`, `sys_mprotect()`.

### exec
`exec.c: load_elf()` creates a region per program segment and copies the file's bytes into fresh frames; the part of `.bss` past the file's data is left to demand-zero.

### `malloc` in user programs
`user/libc/malloc.c`. One explicit free list with boundary tags (the OSTEP chapter 17 allocator): first fit (`find_fit()`), splitting (`place()`), immediate coalescing with both neighbours (`coalesce()`). The heap grows with `sbrk` in steps of at least 64 KiB; a request of 128 KiB or more gets its own `mmap`. `mallocwatch` draws this after every call.

---

## 10. Synchronization

### In the kernel
Everything is in `kernel/sched/sched.c`, declared in `kernel/include/kernel/sched.h`.

- **Wait queues**: `struct wait_queue`. One primitive, `sleep_until()`, puts the current process to sleep; `wq_sleep()`, `wq_wake_one()`, `wq_wake_all()` are built on it. The standard pattern (interrupts off, `while (!condition) wq_sleep(...)`, interrupts back) is shown in the comment at the top of `sched.h`.
- **Mutex**: `struct mutex`, `mutex_lock()`, `mutex_trylock()`, `mutex_unlock()`. A sleeping lock. `mutex_unlock()` wakes one waiter, which then tries for the lock again.
- **Condition variable**: `struct condvar`, `cv_wait()`, `cv_wait_intr()` (can be interrupted by a signal), `cv_signal()`, `cv_broadcast()`. `cv_wait()` releases the mutex and sleeps without a gap in between, and holds the mutex again when it returns.

Project 6 is code that *uses* these (in `kernel/labs/lab6_sync.c`), run in preemptible kernel threads so that races really happen.

### Pipes
`kernel/ipc/pipe.c`. A pipe is a 16 KiB bounded buffer (`PIPE_BUFFER_SIZE`) with a mutex and two condition variables, "not empty" and "not full" (`struct bounded_buffer` in `kernel/ipc/bounded_buffer.h`; the contract for reading and writing is in the comment at the top of that header). Writes of up to 4096 bytes are atomic.

**The end-of-file rule.** The kernel counts open *ends*, and an end is only closed when the last descriptor referring to it is closed, in every process. `fork()` and `dup2()` both create more descriptors for the same end. So:

- A reader gets end of file (read returns 0) only when the buffer is empty **and no process anywhere still has the write end open**, including the reader itself.
- A writer gets `EPIPE` and SIGPIPE only when **no process anywhere still has the read end open**.
- Otherwise a reader of an empty pipe, or a writer to a full one, sleeps.

`/usr/demo/sync-pipe-eof` shows all three cases.

### Threads in user programs
`user/libc/pthread.c` and `semaphore.c`, on top of `kernel/proc/thread.c: sys_futex()`. A futex is "sleep if this word in my memory still has this value" and "wake sleepers on this word". An uncontended `pthread_mutex_lock()` never enters the kernel; the kernel is only involved when a thread has to wait or a waiter has to be woken, which is why `lockwatch` shows only those moments unless you add `-v`. `man 7 pthreads` lists what is supported.

---

## 11. Files and the file system

### Three layers
Described at the top of `kernel/include/kernel/file.h`:

1. **Descriptor**: a small integer, per process (`kernel/fs/fdtable.c`).
2. **Open file** (`struct file`): offset, flags, a reference count, and a table of operations (`struct file_ops`: read, write, lseek, release ...). `fork()` and `dup2()` make another descriptor point at the *same* `struct file`, which is why parent and child share a file offset.
3. **The object**: a file on disk, a pipe, a terminal, a device.

`fd_close()` drops one reference. Only when the last reference goes does `file_put()` call the object's `release` (this is the pipe rule from section 10).

### VFS
`kernel/fs/vfs.c`. Each mounted file system supplies a `struct vfs_fs_ops` (lookup, create, read, write, unlink, rename ...). Path lookup is `vfs_resolve_at()`: one component at a time, checking search permission on each directory, crossing mount points, following symbolic links. Three file systems: K36FS (the root and `/home`), FAT32 (`/boot`), devfs (`/dev`). All permission decisions are in `kernel/fs/perm.c`.

### K36FS on disk
The layout is defined in `fs/k36fs/kfs_disk.h`.

- 4 KiB blocks. Block 0 is the superblock; then the journal; then allocation groups, each with a block bitmap, an inode bitmap, an inode table and data blocks; a backup superblock in the last block.
- Inodes are 256 bytes. Inode 1 is the root directory.
- **Files use extents, not the direct and indirect pointers of the textbook's simple file system.** An extent says "logical blocks L to L+n are at physical block P". Extents are kept in a small B+tree whose root is inside the inode (`fs/k36fs/inode.c: kfs_xmap()`).
- **Directories use a hash table** (extendible hashing) rather than a linear list of entries (`fs/k36fs/dir.c: kfs_dir_lookup()`).
- Every metadata block carries a checksum.

### The journal
`fs/k36fs/journal.c`; the comment at the top summarizes the protocol.

- Only metadata is journaled (whole blocks). File contents are written straight to their final place.
- One operation is bracketed by `kfs_tx_begin()` and `kfs_tx_end()`, calling `kfs_tx_dirty()` before changing each metadata block. Many operations are batched into one transaction.
- `kfs_commit()`: write the changed blocks into the journal, flush the disk, write the commit record, flush again. Only after the commit record is durable does the transaction count.
- `kfs_checkpoint()` later copies committed blocks to their home locations and frees journal space.
- **Ordered mode** means the data of newly allocated blocks reaches the disk before the commit that makes metadata point at it, so a committed file never points at garbage.
- After a crash, mounting replays committed transactions and ignores an uncommitted one. That recovery code is prebuilt; writing it is Project 7.

`fsync()` goes `sys_fd.c: sys_fsync()` → `kfs_sync()` → `kfs_commit()` plus a disk flush. The disk drivers poll; there is no disk interrupt and no block cache below the file system.

`iowatch -j /usr/demo/io-fsync` shows a commit step by step.

---

## 12. How the viewers see inside

When tracing is on, hooks throughout the kernel write 128-byte event records into a ring of 4096 (`kernel/trace/trace.c`). System calls, interrupts, scheduling decisions, fork and exit, page faults, lock waits and disk requests all have events. Each hook is a single test when tracing is off. `strace`, `ktrace` and the `*watch` viewers read that ring through two system calls; none of them uses `ptrace`.

Two consequences: only **one** tracing program can run at a time, and a very fast loop can overflow the ring, in which case events are dropped and counted rather than slowing the system.

The viewers can also ask the kernel to hold the whole system after each event (`-s MS` slow motion, `-S` single step).

---

## 13. What kern36 does not have

Do not go looking for these in the source; they are not there.

- A second CPU, or any true parallelism.
- Swap, page replacement, or a page cache. Out of memory kills the faulting process.
- File-backed `mmap`. Address-space randomization.
- A view of TLB hits and misses (x86 has no instruction to read the TLB). `pagewatch -v` does count invalidations.
- Real segmentation or base-and-bounds (x86-64 ignores segment base and limit in 64-bit mode).
- Dynamic linking: every program is static.
- Disk scheduling or seek times (the disk is emulated and polled).
- Spinlocks, read-write locks, thread cancellation.
- Job control stop (Ctrl+Z), `SA_RESTART`, core dumps.
- `gcc` inside kern36 (it has its own `cc`), `python3`, `git`.

To see multi-core behaviour or swapping, use Ubuntu.

---

## 14. Reading the rest of `docs/`

The other pages in `docs/` are the design notes written while kern36 was being built. They go deeper than this map. Three things to keep in mind:

- They describe the full kernel, so they sometimes name source files that your tree has only as prebuilt objects (section 3).
- `docs/CONVENTIONS.md` is mostly addressed to the team that built kern36 (ownership tables, git rules). The parts that matter to you are summarized in section 1.
- Where a design note and the code disagree, the code is right. Tell your instructor so the note gets fixed.

Start with `docs/observing.md` (the viewers), `docs/process.md` (processes, memory, scheduling) and `docs/io.md` (files, pipes, terminals).
