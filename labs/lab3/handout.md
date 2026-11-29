# Project 3: A system call

ECE 3600 Operating Systems. Follows lecture L03, *Limited Direct Execution* (OSTEP
chapter 6: user and kernel mode, the trap, the trap table, return-from-trap).

## Goals

- Follow one system call from a C program, through the `syscall` instruction (a trap),
  into the kernel and back.
- Add a system call to kern36: its number, its kernel handler, and test it with a program.
- Handle user pointers the way a kernel must: never trust them, copy with
  `copy_to_user`, return `-EFAULT` instead of crashing.

## Background: the trap path in kern36

OSTEP describes limited direct execution: user programs run directly on the CPU in user
mode; to do anything privileged they execute a **trap** instruction, which switches to
kernel mode and jumps to a handler the kernel registered at boot in the **trap table**;
the kernel saves the user registers on the process's **kernel stack**, does the work, and
executes **return-from-trap**, which restores the registers and user mode. In kern36, on
x86-64:

| OSTEP | kern36 |
|---|---|
| trap instruction | `syscall` (in the C library: `__sc6` in `user/libc/internal.h`) |
| trap table | MSR LSTAR, set at boot to `syscall_entry` (`kernel/arch/x86_64/uentry.S`) |
| kernel stack | 32 KiB per process; `syscall_entry` switches to it and saves all user registers |
| system-call number | register RAX; arguments in RDI, RSI, RDX, R10, R8, R9 |
| the kernel's table lookup | `syscall_dispatch()` in `kernel/syscall/table.c`, generated from `syscall_list.h` |
| return-from-trap | `iretq` in `ret_to_user`; the result is in RAX |

Read `docs/process.md`, section "The life of a system call", for every step of
`write(1, buf, 5)`. A handler returns a value >= 0 or a **negative** errno (`-ESRCH`);
the C library wrapper turns that into `-1` with `errno` set.

## The worked example: k36_uptime_ms (read it; nothing to write)

A system call lives in five places. `k36_uptime_ms()` (milliseconds since boot) is
complete in your tree; open each file:

1. **Number**: `kernel/include/kernel/syscall_list.h`, line
   `SYSCALL(1200, k36_uptime_ms, L)`. This one list generates the declaration of
   `sys_k36_uptime_ms` and the table entry that `syscall_dispatch` searches.
2. **Handler**: `kernel/syscall/sys_uptime.c`: `long sys_k36_uptime_ms(long a0, ... a5)`.
   Every handler takes six `long`s (the six argument registers) and casts what it needs.
3. **Wrapper**: `user/libc/k36_labs.c`: `return __sys_ret(__sc0(SYS_k36_uptime_ms));`
4. **Declaration**: `user/include/k36_labs.h`: the number and the prototype.
5. **Program**: `user/labs/uptime_ms.c`. Run `uptime_ms` in kern36.

## Your task (core, 100 points)

Add the system call

    long k36_getprocname(int pid, char *buf, size_t len);    /* number 1201 */

It copies the name of process `pid` (`0` means the caller), with its terminating NUL,
into the user buffer `buf` of `len` bytes, and returns the length of the name. Errors,
checked in this order:

| Condition | Result |
|---|---|
| `pid < 0`, or no process has this pid | `-ESRCH` |
| `len < strlen(name) + 1` (also `len` negative) | `-ERANGE`, and `buf` is not touched |
| `buf` is not writable user memory (NULL, unmapped, read-only, a kernel address) | `-EFAULT` |

Places 3, 4 and 5 are done for you (the wrapper and declaration are already in the C
library, the test program is `user/labs/getprocname.c`). You edit two files:

1. **`kernel/include/kernel/syscall_list.h`**: replace the `TODO(lab 3)` comment by
   `SYSCALL(1201, k36_getprocname, L)` (keep the list sorted by number).
2. **`kernel/syscall/sys_lab3.c`**: write `sys_k36_getprocname()` following the
   pseudo-code in its `TODO`. Useful kernel functions: `proc_current()`,
   `proc_by_pid(pid)` (NULL if there is no such process), `proc_name(p)`, `strlen`, and

        int copy_to_user(void *user_dst, const void *src, size_t n);   /* 0 or -EFAULT */

**Why copy_to_user?** `buf` comes from the user program and can be anything. The kernel
runs with the user's page tables, so `memcpy(buf, name, n)` "works" for a good pointer,
but for a bad one the CPU raises a page fault *in kernel mode*, and kern36 (like any
kernel without an exception-fixup table) panics: one bad argument would crash the whole
machine. `copy_to_user` first checks that every byte is user memory the process may write
(`kernel/mm/uaccess.c`), and returns `-EFAULT` otherwise.

Then `make run` and try `getprocname`, `getprocname 1`, `getprocname 99999`,
`ps`, and `make grade PROJECT=3`.

## Testing and grading

`make grade PROJECT=3` (about 15 s; two boots, the bad-pointer tests run in their own boot so
that a kernel panic there does not hide your other results):

| Test | Points |
|---|---|
| pid 0 / own pid: name and length | 20 |
| the parent and every process `ps` lists | 20 |
| exact-size buffer; a 31-character name | 10 |
| ESRCH (no such pid, negative pid) | 10 |
| ERANGE (short, zero, negative len; buffer untouched) | 10 |
| EFAULT for a read-only, unmapped, kernel and NULL pointer, kernel survives | 30 |

If every test says `ENOSYS`, the kernel does not know number 1201: check step 1.

**Submit** `kernel/include/kernel/syscall_list.h` and `kernel/syscall/sys_lab3.c`.

## Hints and common mistakes

- Return **negative** errno values: `return -ESRCH;`, not `ESRCH` and not `-1`.
- Copy `strlen(name) + 1` bytes: the NUL too. Check the length **before** copying.
- `len` arrives as a `long`; compare it as a signed value first (`len_arg < 0`), then as
  `size_t`.
- A kernel panic during the bad-pointer tests means some code wrote to `buf` directly.
- To read your handler's messages, `kprintf("lab3: pid %d\n", pid)` prints on the console
  and in `build/serial.log` (remove it before you submit).

## Stretch (bonus 20): counting system calls

Add `long k36_syscount(void)` (number 1202): how many system calls the calling process
has made, this one included. `syscall_dispatch()` already calls `lab3_count_syscall(nr)`
(in `sys_lab3.c`) at the start of **every** system call. Keep one counter per process in
the given `counters[]` table, indexed by the process-table slot `p->slot`; remember the
pid in it, so that a new process in a reused slot starts from 0. Add the `SYSCALL(1202,
k36_syscount, L)` line and write `sys_k36_syscount()`. The program `syscount` (in
`user/labs/syscount.c`) shows how many system calls the C library makes before `main`.
Tests: 10 `getpid()` calls add exactly 11 (with the second `k36_syscount`); a forked child's
first call returns 1.
