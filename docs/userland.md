# Userland (milestone 3): C library, init, shell, utilities

Everything in `user/` is written from scratch for kern36 and built with the host gcc
against our own headers and library (`-nostdinc -nostdlib`); the host glibc is never
linked into anything installed. Because the kern36 system call ABI is Linux x86_64's,
the same static binaries also run on the Linux build machine, which is how most of the
testing is done.

| Path | Contents |
|---|---|
| `user/include/` | the C library headers (stdio.h, stdlib.h, unistd.h, ..., `k36.h`, `k36_kinfo.h`) |
| `user/crt/crt0.S` | `_start`: the program entry point |
| `user/libc/` | **libk36c**, the C library (one file per area, see below) |
| `user/lib/` | `libk36util.a`: helpers shared by the utilities, and the regex engine (`regex.c`) |
| `user/sh/` | the shell |
| `user/sbin/` | `init`, `reboot` (also installed as `halt` and `poweroff`) |
| `user/bin/` | one file per program in `/bin` |
| `user/tests/` | libc test, shell tests, utility tests, kern36 test driver, kernel reproducers |
| `user/tools/` | `k36-cc` (compiler wrapper for labs), `k36serial.py` (drive kern36 over serial) |
| `rootfs/etc/` | `rc`, `profile`, `inittab`, `motd`, `hostname`, `passwd`, `group`, `shadow`, `sudo.conf` |
| `rootfs/.k36fs-owners` | ownership map for the image (milestone 4: homes, `/etc/shadow` 0600, set-user-ID programs) |
| `rootfs/usr/share/doc/` | the on-system user guide (`README`, `shell.txt`, `commands.txt`) |

## Building

    make user O=/tmp/x                 # = make -C user O=/tmp/x: objects in /tmp/x/user, tree in /tmp/x/user-root
    make -C user O=/tmp/x test         # libc, shell and utility test suites on the host
    make -C user O=/tmp/x tests-root   # stage the test suites in /tmp/x/user-tests-root
    make fsimage O=/tmp/x ROOTFS_EXTRA=/tmp/x/user-tests-root   # image with /tests

- Flags: `-std=gnu11 -O2 -g -Wall -Wextra -ffreestanding -nostdinc -isystem user/include
  -fno-stack-protector -fno-pie`, linked `-static -no-pie -Wl,-Ttext-segment=0x400000` with
  `crt0.o`, the program, `libk36util.a`, `libk36c.a`. libc itself also gets `-fno-builtin
  -fno-tree-loop-distribute-patterns` (so gcc does not turn the loop in `memset` into a call
  to `memset`). Zero warnings.
- **Floating point** is one variable: `USER_FPU=1` (normal) or `USER_FPU=0`
  (`-mgeneral-regs-only -D__K36_NO_FLOAT`: no SSE/x87 instruction anywhere, `printf("%f")`
  prints `%f` literally, no `strtod`/`math.h`). The default is 1 when `docs/process.md` has
  the section "Floating point and SSE" (it does: the kernel saves FPU state per process).
  The flags are recorded in `$(B)/.cflags`; changing them rebuilds everything.
- Installed programs are stripped; the unstripped ones (for `gdb`, `addr2line`) stay in
  `$(O)/user/prog/`.
- `EXTRA_CFLAGS="-DK36_VALGRIND -idirafter /usr/include"` builds a variant whose malloc tells
  valgrind about its blocks (used for the memory-error checks below).

## The C library (libk36c)

POSIX threads (`<pthread.h>`, `<semaphore.h>`, below), "C" locale only, UTC only.

| File | What |
|---|---|
| `internal.h`, `sys.c` | the raw `syscall` instruction (`__sc6`), errno conversion (`__sys_ret`), one wrapper per system call |
| `start.c` | `__libc_start` (argc/argv/environ/auxv), `exit`/`atexit`/`_exit` |
| `string.c`, `ctype.c`, `strerror.c` | string.h, strings.h, ctype.h; glibc wording for `strerror`/`strsignal` |
| `stdio.c` | FILE streams with buffering (see below), fopen/fdopen/freopen, getline, fseek ... |
| `printf.c`, `fmt_float.c` | the formatting engine for the whole printf family; exact %f/%e/%g |
| `scanf.c` | sscanf/fscanf/scanf |
| `malloc.c` | the allocator (see below) |
| `stdlib.c`, `strtod.c`, `env.c`, `exec.c` | strto*, qsort, bsearch, rand, abort, mkstemp, realpath; strtod; environment; exec family, `system` |
| `signal.c`, `setjmp.S`, `sigsetjmp.c` | sigaction with the `rt_sigreturn` restorer, sigprocmask, sigset ops; setjmp/longjmp |
| `time.c`, `termios.c`, `dirent.c` | gmtime/timegm/strftime; termios over TCGETS/TCSETS; opendir/readdir over getdents64 |
| `getopt.c`, `err.c`, `pwd.c`, `fnmatch.c`, `math.c`, `misc.c` | getopt(_long), err/warn, /etc/passwd, /etc/group and /etc/shadow (`getpw*`, `getgr*`, `getspnam`, `getgrouplist`, `initgroups`, `fget*ent`), wildcard matching, a small math.h, libgen, gethostname, sysconf, `k36_is_kern36` |
| `pthread.c`, `clone.S`, `semaphore.c` | threads: `pthread_create/join/exit/detach/self/equal/kill/sigmask`, attributes (detach state, stack size), mutexes (normal, recursive, errorcheck; trylock, timedlock), condition variables (wait, timedwait on CLOCK_REALTIME or CLOCK_MONOTONIC, signal, broadcast), `pthread_once`, thread-specific data (64 keys), `sched_yield`; `<semaphore.h>`: `sem_init/wait/trywait/timedwait/post/getvalue/destroy`; per-thread `errno`; the C library's own lock |
| `sha256.c`, `crypt.c` (milestone 4) | SHA-256, HMAC-SHA256, PBKDF2 (`<sha256.h>`); `$k36$` password hashes `crypt`, `crypt_make`, `crypt_verify` (constant time) and `getpass_tty` (`<crypt.h>`); see docs/security.md |

**How a program starts.** The kernel's `execve` loads the ELF and builds the Linux start-up
stack (argc, argv pointers, NULL, envp pointers, NULL, auxv pairs ending in AT_NULL) and
jumps to the ELF entry point, `_start` in `crt0.S`, with RSP at argc. `_start` clears RBP
(end of the frame chain), passes RSP to `__libc_start` and aligns the stack to 16 bytes.
`__libc_start` computes `argv = sp + 1`, `envp = argv + argc + 1`, sets `environ` and
`__progname`, reads AT_PAGESZ from the auxiliary vector, and calls
`exit(main(argc, argv, envp))`. `exit` runs the `atexit` functions, flushes all stdio
streams, and makes the `exit_group` system call.

**System calls.** `__sc6(nr, a..f)` is inline assembly: number in RAX, arguments in RDI,
RSI, RDX, R10, R8, R9, `syscall`, result in RAX, RCX/R11 clobbered. A result in
-4095..-1 is stored negated in `errno` and the wrapper returns -1. Only system calls from
`kernel/include/kernel/syscall_list.h` are used (verified with strace, see Testing).

**Threads.** `pthread_create` maps a stack with `mmap` (256 KiB by default, a `PROT_NONE`
guard page at the bottom, the thread control block `struct __pthread` at the top) and calls
`clone` (`clone.S`) with the flags musl uses: the kernel makes a thread of the same process
(shared memory, descriptors, handlers; docs/process.md "Threads"), sets its FS base to the
control block (`%fs:0` points to itself, so `pthread_self` and `errno` are one instruction
away) and writes its id into `t->tid`. When the thread ends, the kernel writes 0 there and
wakes a futex waiter: `pthread_join` sleeps on that word, then unmaps the stack. A detached
thread frees its own stack on the way out (`__unmapself`: munmap and exit without touching
the stack in between). A list of the threads not yet joined or gone (`thread_list`) lets a
second `pthread_join`, or a `pthread_detach` after it, return ESRCH. Locks are futex words:
a mutex is 0 (free), 1 (locked) or 2 (locked,
maybe waiters); lock = one compare-and-swap 0 -> 1, and only if that fails the thread
sleeps in `FUTEX_WAIT`; unlock = exchange with 0 and `FUTEX_WAKE` only if the old value
was 2 (Drepper, "Futexes Are Tricky"). An uncontended lock/unlock makes no system call. A
condition variable is a sequence word: wait reads it, unlocks the mutex and sleeps while
the word is unchanged, so a signal between the unlock and the sleep is never lost; signal
and broadcast increment it and wake one or all, but only if a waiter is registered
(Mesa semantics: re-check the condition in a `while`). A woken waiter stops touching the
condition variable before it takes the mutex back, and `pthread_cond_destroy` waits for the
woken ones to get that far, so a program may destroy and free one right after a broadcast
(POSIX allows it). Destroying one that a thread is still blocked on (undefined in POSIX)
waits for ever, as on glibc. A semaphore's value is its futex
word. `pthread_once` and the C library's own recursive lock work the same way. Every futex
call passes a hint (mutex, condition variable, semaphore, join) in its unused last argument
for lockwatch; Linux ignores it, so these programs also run on a Linux host.

**One thread costs nothing.** Until the first `pthread_create` a program has one thread,
FS base 0 (so `%fs:0` must not be read: `__pthread_self` is a `volatile` asm that the
compiler cannot move above the `__libc_threaded` test), `errno` is a static int and
`__libc_threaded` is 0: malloc and stdio take no
locks, `fork` is the plain system call. The first `pthread_create` gives the main thread a
control block (`arch_prctl(ARCH_SET_FS)`) and moves `errno` into it. So a program that never
creates a thread makes the same system calls, has the same heap and shows the same
`mallocwatch` output as before.

**Thread safety.** `errno` is per thread (`#define errno (*__errno_location())`). `malloc`,
`free`, `realloc`, `calloc`, `malloc_check` and `malloc_stats` hold one lock (simple and
enough for a teaching allocator). stdio has one recursive lock per stream, taken by every
public function (a `printf` from one thread is never mixed into another's line, and a thread
blocked reading stdin does not hold up writers of stdout), plus one for the list of open
streams; flushing other streams (before a read, at exit) only takes the streams that are
free. `fork` in a threaded program takes the malloc and stdio locks first and releases them
in both processes, so the child can use malloc and printf; it does not wait for a stream
whose owner is blocked in `read` (another thread in `fgets(stdin)`: that may never end),
whose fields stay as they were before the read, and it sleeps while it waits for a busy
stream. The lock order (`__stdio_lock`, then a stream's lock, then malloc's) is written at
the top of `stdio.c`, with every function that holds two. The last thread to call `pthread_exit`
ends the process with `exit(0)`, which flushes stdio. Not thread-safe: `strtok`,
`getpw*`/`getgr*` (static buffers, as POSIX allows), `getopt`, `rand`, `setenv`.

**stdio.** A FILE is a descriptor plus one buffer used for reading or writing at a time.
stdout is line-buffered on a terminal (decided at first use), fully buffered otherwise;
stderr is unbuffered. Reading from any stream first flushes line-buffered output (so a
prompt appears before `fgets`). Large reads/writes bypass the buffer. All streams are on a
list that `exit` flushes. Interrupted system calls (EINTR) are retried: kern36 does not
implement SA_RESTART.

**printf** formats `%[flags][width][.prec][length]conv` with flags `- + space # 0`, `*`
width/precision, lengths hh h l ll j z t L, conversions d i u o x X c s p n % and f F e E g
G. Floating point is printed exactly: the double is converted to its exact decimal
expansion with a small base-10^9 big integer (m * 2^e, or m * 5^-e / 10^-e), then rounded
half-to-even on the digit string, so the output matches glibc digit for digit (checked
against 2700 glibc-generated cases). `strtod` collects up to 19 digits exactly and scales in
80-bit long double: exact for typical input, last-bit accuracy not guaranteed.

**malloc** (`libc/malloc.c`, written as course material on OSTEP chapter 17): an explicit
doubly linked free list with boundary tags (a header and a footer holding size and in-use
bit in every block), first fit (or best fit: `FIT_POLICY`), splitting of large blocks,
immediate coalescing with both neighbours on `free`, a prologue/epilogue sentinel per
arena so coalescing never runs off the end. The heap grows with `brk`, falling back to
`mmap` arenas; requests of 128 KiB or more get their own `mmap`. `MALLOC_CHECK=1` in the
environment checks the whole heap on every call and fills new/freed memory with 0xAA/0xDD;
`malloc_check()` and `malloc_stats()` can be called from programs.

## init (/sbin/init)

PID 1. Opens the console on 0/1/2 if needed, `setsid()` + `TIOCSCTTY`, ignores the job
control signals, and reads `/etc/inittab` (`ID:ACTION:COMMAND`, actions `sysinit`, `wait`,
`once`, `respawn`, `shutdown`; a built-in default is used when the file is missing):

    rc:sysinit:/bin/sh /etc/rc
    console:respawn:/bin/login

The installed `/etc/inittab` has `tty1:respawn:/bin/login` ... `tty4:respawn:/bin/login`:
an ID that names a terminal in /dev (the virtual consoles, docs/io.md section 6) runs the
command there, opened on 0/1/2 after `setsid()` (the busybox convention); other IDs use
init's own console (= tty1). A leading `-` runs a login shell (`argv[0]` = `-sh`, which
reads `/etc/profile`). Each started command gets its own session with its terminal as
controlling terminal and its process group in the foreground. init then waits forever with `waitpid(-1)`: this reaps
every orphan (they are re-parented to PID 1) and restarts `respawn` entries (with a pause if
one exits five times within two seconds each). **Milestone 4**: the console runs
`/bin/login` (user name, password, then the user's shell; docs/security.md section 8).
Autologin for tests and demos: `tty1:respawn:/bin/login -f root` (`-f` is accepted from
root only). The milestone-3 behaviour is `tty1:respawn:-/bin/sh`.

Shutdown: `halt`, `reboot`, `poweroff` (one program, `/sbin/reboot`) send init SIGUSR1,
SIGTERM, SIGUSR2 (busybox convention; SIGINT also reboots). init runs `shutdown` entries,
sends SIGTERM to all processes (`kill(-1)`), waits up to 2 s, sends SIGKILL, `sync`s,
`umount("/")`s and calls `reboot(2)`. `reboot -f` skips init. These programs refuse to
run unless `uname` says kern36 (protection for students trying them on Linux).

## The shell (/bin/sh)

### Structure

| File | Role |
|---|---|
| `lex.c` | text -> tokens. Words keep their quotes; the lexer only finds where a word ends (skipping `'...'`, `"..."`, `$(...)`, `${...}`, `$((...))`, `` `...` ``); reads here-document bodies after the newline |
| `parse.c` | tokens -> syntax tree (`struct node`), recursive descent, one function per grammar rule |
| `expand.c`, `glob.c`, `arith.c` | word expansion: tilde, parameters, command substitution, arithmetic, field splitting, pathname expansion, quote removal |
| `exec.c` | runs trees: fork/exec, pipelines, redirections, jobs, `set -e`, traps |
| `builtins.c` | the builtins |
| `vars.c` | variables (hash table), environment, positional parameters, functions, aliases |
| `lineedit.c` | the interactive line editor and history |
| `main.c` | options, start-up files, the read-parse-execute loop |

The input loop reads one line, appends it to the parser's buffer and tries to parse one
complete command. If the text ends inside a construct (`if` without `fi`, an open quote,
a trailing `|`) the parser answers *incomplete*: the shell prints `$PS2` (`> `), reads
another line and parses the command again from its start. Each complete command is
executed before the next one is parsed, so a script can define a function and call it on
the next line, and a syntax error later in a file does not prevent earlier commands.

Expansion builds each word in an "xbuf": every character carries a flag saying whether it
was quoted, came from an unquoted expansion (subject to field splitting) or was literal
text (may be a glob character), plus zero-width markers for field breaks (`"$@"`) and for
"quotes were here" (so `""` is one empty argument). Splitting and globbing then only look
at the flags.

### Supported grammar

    command_line : list (NEWLINE | EOF)
    list         : and_or ((';' | '&' | NEWLINE) and_or)* [';' | '&']
    and_or       : pipeline (('&&' | '||') newlines pipeline)*
    pipeline     : ['!'] command ('|' newlines command)*
    command      : simple_command | compound_command redirection* | NAME '(' ')' compound_command
                 | 'function' NAME ['(' ')'] compound_command
    compound_command : '(' list ')' | '{' list '}' | if | while | until | for | case
    if           : 'if' list 'then' list ('elif' list 'then' list)* ['else' list] 'fi'
    while/until  : ('while' | 'until') list 'do' list 'done'
    for          : 'for' NAME [newlines 'in' WORD*] (';' | NEWLINE) newlines 'do' list 'done'
    case         : 'case' WORD newlines 'in' newlines (['('] WORD ('|' WORD)* ')' [list] [';;'] newlines)* 'esac'
    simple_command : (ASSIGNMENT | redirection)* WORD (WORD | redirection)*
    redirection  : [N] ('<' | '>' | '>>' | '>|' | '<>' | '<&' | '>&' | '&>' | '&>>' | '<<' | '<<-') WORD

- Quoting: `'...'`, `"..."` (with `\$ \` \" \\` and line continuation), backslash; `#` comments.
- Expansions: `~`, `~user`; `$NAME ${NAME} $0-$9 ${10} $# $@ $* $? $$ $! $-`;
  `${N:-w} ${N-w} ${N:=w} ${N=w} ${N:+w} ${N+w} ${N:?w} ${N?w} ${#N} ${N#p} ${N##p} ${N%p} ${N%%p}`;
  `$(...)` and `` `...` ``; `$((...))` with C operators, assignments, `++`/`--`, `?:`,
  hex/octal; IFS field splitting (white-space and non-white-space rules); `*`, `?`,
  `[...]`/`[!...]`/`[[:class:]]` globbing, sorted, dot files only with an explicit dot.
- Redirections: `< > >> >| <> n>file n<&m n>&m n>&- &> &>>`, here-documents `<<` and `<<-`
  (expanded unless the delimiter is quoted). `exec` without a command makes them permanent.
- Builtins: `. : [ alias bg break cd command continue echo eval exec exit export false fg
  getopts help history jobs kill local printf pwd read readonly return set shift source
  test trap true type umask unalias unset wait which`. `set -e -x -u -f -v -n` (also
  `-o name`). Assignments before regular builtins and functions are temporary; before
  special builtins they persist (POSIX).
- Scripts: `sh FILE ARGS`, `sh -c CMDS [NAME ARGS]`, `sh -s`, reading from a pipe, `#!`
  scripts (by the kernel), and files without `#!` (run by the shell in a child, like POSIX
  `execvp`). Login shells read `/etc/profile` and `~/.profile`; interactive shells `$ENV`.
- Interactive mode (stdin and stderr are terminals, or `-i`): the line editor (raw
  termios mode, horizontal scrolling, Left/Right, Home/End, Delete, Backspace, Ctrl+A/E/B/F/
  U/K/W/L/T, Alt+B/F/D, Up/Down history saved in `~/.sh_history`, Tab completion of
  commands, builtins, functions, aliases and paths with a column listing when ambiguous,
  Ctrl+C cancels the line), the terminal is restored before each command runs, `$PS1`
  escapes `\u \h \w \W \$ \n \t \e \j \!`, every pipeline in its own process group that
  is made the terminal's foreground group, "Done"/"Exit N" notices for background jobs at
  the next prompt, `jobs`, `fg`, `bg`, `kill %N`, `wait`. SIGINT at the prompt only
  redraws; SIGQUIT/SIGTSTP/SIGTTIN/SIGTTOU are ignored by the shell, reset in children.

### Worked example: `ls -l | grep txt | wc -l` typed at the prompt

1. `le_readline` returns the line; `parse_command` builds `N_PIPE` with three `N_CMD` kids;
   `run_tree` -> `exec_node` -> `run_pipeline(kids, 3, fg)`.
2. Command 1 (`ls -l`): `pipe()` -> fds 3 (read) and 4 (write). `fork()`:
   - child A: `setpgid(0, 0)` (a new group, pgid = A), `tcsetpgrp(tty, A)`, default
     signal actions, `close(3)`, `dup2(4, 1)`, `close(4)`; then `exec_node(cmd, EX_NOFORK)`
     expands the words, applies the command's own redirections, finds `/bin/ls` along
     `$PATH` and calls `execve("/bin/ls", ["ls","-l"], environ)`.
   - parent: `setpgid(A, A)` (also done in the parent, so the group exists before the
     parent's `tcsetpgrp`), `close(4)`, remembers fd 3 as the input of the next command.
3. Command 2 (`grep txt`): `pipe()` -> fds 4 and 5. `fork()`:
   - child B: `setpgid(0, A)`, `dup2(3, 0)`, `close(3)`, `close(4)`, `dup2(5, 1)`,
     `close(5)`, `execve("/bin/grep", ...)`.
   - parent: `setpgid(B, A)`, `close(3)`, `close(5)`; fd 4 is the next input.
4. Command 3 (`wc -l`): no pipe. `fork()`: child C: `setpgid(0, A)`, `dup2(4, 0)`,
   `close(4)`, `execve("/bin/wc", ...)`; parent: `setpgid(C, A)`, `close(4)`.
   Now each pipe has exactly one writer and one reader, and the shell holds no pipe ends.
5. The parent: `tcsetpgrp(tty, A)` (the job owns the terminal: Ctrl+C sends SIGINT to
   A, B and C), then `waitpid(A)`, `waitpid(B)`, `waitpid(C)`. When `ls` exits, its end of
   pipe 1 closes, `grep` reads end-of-file, finishes and exits, and so on down the line.
6. `tcsetpgrp(tty, shell_pgid)`; `$?` = the status of C (128+N if a signal killed it, with
   a "Segmentation fault"-style message for signals other than SIGINT/SIGPIPE).

A single external command is the same with one element and no pipe. Builtins and
functions outside a pipeline run in the shell process: the redirected descriptors are
first copied to descriptors >= 10 (close-on-exec), and put back afterwards.

## Programs

| | |
|---|---|
| files | `ls cat cp mv rm ln mkdir rmdir touch chmod stat du df find` |
| text | `head tail wc sort uniq cut tr tee grep xargs seq hexdump cmp more echo basename dirname yes edit kilo vi` |
| system | `ps kill free uptime date uname hostname id whoami groups env printenv which sleep sync clear true false mount umount lsblk lspci memmap cpuinfo dmesg` |
| tracing | `strace ktrace` (kernel event tracing, docs/tracing.md) |
| virtual memory (round 2) | `pagewatch memwatch mallocwatch` (package `vm-tools`, docs/observe-vm.md); `lockwatch iowatch` are in package `observe-iosync`; demos `user/demo/vm-*.c alloc-*.c` |
| observing (round 2) | `narrate schedwatch procwatch lockwatch iowatch demo` (scheduler, processes, locks, pipes and the disk live, slow motion, steps; lecture demos in /usr/demo; docs/observing.md, `man observing`) |
| users (milestone 4) | `login su passwd sudo chown chgrp` (`su`, `passwd`, `sudo` set-user-ID root) |
| inspection (November 2026) | `top less man time file ldd readelf` (package `sysutils`) |
| sbin | `init reboot halt poweroff useradd userdel groupadd usermod` |
| demos | `hello args forktest pipetest spin napper memhog crash` |

One-line descriptions are in `rootfs/usr/share/doc/commands.txt` and in the comment at the
top of each source file. `grep` uses `user/lib/regex.c`: BRE and ERE (`. [] [^] [[:class:]]
^ $ * + ? {n,m} | ()`, `\w \s \< \> \b`, GNU-style `\+ \? \|` in BRE), compiled to an NFA
program and simulated without backtracking, leftmost-longest. `ps`, `lsblk`, `lspci`,
`mount` (listing) and `memmap` use the kern36 system calls `k36_procinfo` and `k36_kinfo`.

Inspection tools: `top` (k36_procinfo + `K36_KINFO_PROCSTAT`/`CPUSTAT` + sysinfo; on Linux
it reads /proc instead; `-b -n N` batch mode), `less` (pager with backward movement, regex
search, reads keys from the terminal when the text comes from a pipe), `time` (wait4's
rusage), `file`, `ldd` and `readelf` (ELF reading in `user/lib/elfread.c`; `readelf -l` also
explains what `kernel/proc/exec.c` does with the segments).

## The manual

`man` reads plain-text pages from `/usr/share/man/man<S>/<name>.<S>` (`$MANPATH`), sections
searched in the order 1 8 2 5 7. Sources are `user/man/man<S>/`; `make -C user` installs
whatever is there (a wildcard, so new pages need no Makefile change), package `man-pages`.
The page format and how to add a page: `man 7 man` (`user/man/man7/man.7`).
`sh user/tests/man/check.sh BUILD_DIR` (or `make -C user O=... man-check`) checks every page
against those rules and lists programs in /bin and /sbin without a page; `--mine` checks only
the pages present.

## Adding a program

1. Write `user/bin/NAME.c` with `int main(int argc, char **argv)`. Use `<err.h>`
   (`err`/`warn` print "NAME: message: strerror") and `util.h` helpers if useful.
2. `make user O=...` builds and installs it as `/bin/NAME` (every `bin/*.c` is picked up).
   For `/sbin`, put it in `user/sbin/`.
3. For lab code outside the tree: `user/tools/k36-cc -o prog prog.c` (uses `$K36_BUILD`,
   default `build/`), then put it on the image with `make fsimage ROOTFS_EXTRA=dir`.

## Testing

Host (`make -C user O=... test`):
- `tests/libc_test.c`: 3247 checks (printf integer/string/float formats, 2700 float cases
  generated with glibc by `tests/gen/gen_printf_float.c`, strto*, strtod/math, string
  functions with overlap/alignment cases, ctype, qsort on 65 size/pattern combinations,
  bsearch, a 40000-step random malloc/realloc/free workload with content verification and
  `malloc_check`, stdio round trips, sscanf, getopt(_long), environment, time/strftime,
  setjmp, signals incl. SIGSEGV + siglongjmp, fork/wait/pipe/exec, files/directories,
  fnmatch). Also built with `USER_FPU=0` (473 checks) and run with `MALLOC_CHECK=1`.
  The test also compiles against glibc, which validated the expectations.
- `tests/sh/`: 215 shell scripts with expected output (quoting, every expansion, IFS,
  arithmetic, command substitution, pipelines, redirections, here-documents, lists,
  background jobs, subshells, all control structures, functions, globbing, aliases,
  builtins, exit statuses, scripts, error cases). Expected outputs were generated with bash
  (`tests/gen/make_sh_tests.py sh`); 5 deliberate differences are listed in
  `tests/gen/sh_overrides.txt`.
- `tests/util/`: 131 scripts exercising the utilities, expected output from GNU coreutils,
  grep and findutils (`make_sh_tests.py util`; 7 reviewed differences in
  `util_overrides.txt`), including large and binary files and paths with spaces; plus 13
  for kern36's own `ldd file readelf time man less top lspci` (expected output reviewed by
  hand, listed in `util_overrides.txt`; fixtures in `tests/util/data/`).
- `tests/sysutils/pty_test.py` (`make test-interactive`, part of `make test`): `less`, `man`
  and `top` on a pseudo-terminal: keys, screen contents, terminal modes restored.
  `tests/sysutils/k36_interactive.txt` is the same for kern36 in QEMU
  (`python3 user/tools/k36serial.py O_DIR user/tests/sysutils/k36_interactive.txt`).
- strace over all three suites: our binaries use 59 distinct system calls, all in
  `syscall_list.h`.
- valgrind: with the `K36_VALGRIND` build, the shell suite with the shell **and every
  utility** under valgrind, and the utility suite with every utility under valgrind: no
  errors. Leak check: the shell leaks only the body of a function that redefines itself
  while running (deliberate).

Threads: the C library's pthreads and semaphores are tested together with the kernel by
`kernel/tests/threads/run.sh` (docs/process.md, "Verification"); the test programs also run
on a Linux host, which is how they were developed.

Milestone 4 additions: `libc_test` checks SHA-256/HMAC/PBKDF2 against the FIPS and RFC
vectors, the `$k36$` hash format (default hashes, fresh salts, locked and malformed fields)
and the account-file parsers (3277 checks with floating point, 503 without). `start.c` keeps
the auxiliary vector (`getauxval`, `<sys/auxv.h>`) and in secure mode (AT_SECURE) drops
`MALLOC_CHECK` and `TMPDIR` from the environment. `user/tools/k36serial.py` logs in
automatically when the console shows `login:` (root/root; `K36_LOGIN=user:password` or
`none`). The permission and account tests are `user/tests/perm/run.sh` (docs/security.md).

kern36 (`tests/k36/run_all.sh`, staged with `tests-root`): the libc test (both builds), the
215 shell tests, the 131 utility tests and `stress.sh` (300 iterations of command
substitution + exec, a 50000-line pipeline `cat | grep | sort -rn | uniq -c | sort -rn |
head | wc`, 8 background jobs, forktest/pipetest, a file-system workload) all pass inside
kern36 in QEMU; `fsck.k36fs` is clean after `halt`. `user/tools/k36serial.py O_DIR SCRIPT`
boots QEMU with the serial port on a socket and drives the shell (used for the interactive
checks: line editing keys, history, Tab completion, Ctrl+C on a foreground job (`$?` =
130), background jobs and notices, `more`, `kilo`, `halt`, `reboot`).

## Limitations

- libc: no locales/wide characters, no time zones (UTC), `strtod` not always correctly
  rounded, `%a` prints decimal, long double is formatted via double, `vfork` is `fork`,
  `system()` and `popen`-style helpers minimal (no `popen`).
- threads: no cancellation (`pthread_cancel`), no read-write locks, spin locks, barriers,
  robust, priority-inheritance or process-shared mutexes (process-shared semaphores work),
  no `pthread_atfork`, `pthread_attr_setstack`, scheduling attributes or named semaphores;
  `__thread`/`_Thread_local` variables are not supported by kern36's C library or its
  compiler (musl-built programs have them); one malloc lock for all threads.
- Shell: no `select`, arrays, `[[ ]]`, brace expansion `{a,b}`, `$'...'`, history
  expansion (`!!`), `ulimit`, `times`, `;&` in case; aliases expand in scripts (POSIX) and
  a multi-line command that uses an alias may see it expanded twice after a continuation
  line; `case` patterns inside `$(...)` need the optional leading `(` when the pattern's `)`
  would otherwise close the substitution; `fg`/`bg` cannot resume stopped jobs because the
  kernel does not implement SIGSTOP/SIGTSTP; `read` has no `-t -n -s`; `umask` is octal only.
- grep: no back-references, no `-A/-B/-C` context; ls/grep -r list directories in sorted
  order; `ls -C` pads with spaces, not tabs; `find` has no `-perm`, `-user`, `-mtime`;
  `sort` holds its input in memory; `tail -f` polls once a second; `more` pages forward only
  (`/text` searches forward; `less` goes both ways).
- `dmesg` prints the kernel log ring (`k36_kinfo` `K36_KINFO_KLOG`, see docs/tracing.md).

## Kernel ABI notes found while testing (reproducers in `user/tests/kernel-repro/`)

- `utimensat` sets the access and modification times (checked by `utimensat_times.c`, which
  prints "mtime 0 ok"); `touch -d` and `cp -p` work on K36FS.
- `k36_kinfo(K36_KINFO_MEMMAP)` returns the firmware memory map as text (`kinfo_memmap.c`
  prints "returned N bytes -- ok"), and `memmap` shows it.
- Handled in user space, no change needed: no SA_RESTART (all callers retry EINTR), no
  `rt_sigsuspend`, no stop/continue semantics, `k36_procinfo` reports tty = 1 for every
  process, `sysinfo` has no load averages (uptime prints 0.00).
