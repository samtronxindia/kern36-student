# Project 1: Hello, kern36

ECE 3600 Operating Systems. Follows lecture L02, *Processes and the Process API*
(OSTEP chapters 4 and 5).

This is the warm-up project. It is graded on completion: a submission that builds, boots
kern36 and makes an honest attempt at every part gets full credit; the test score below is
feedback for you.

## Goals

- Build kern36, a small but complete operating system, from source and boot it in QEMU.
- Look around a running OS: processes, programs, the boot log, what happens when a program
  crashes.
- Write a user program (`bits`) for kern36 and run it there.

## Background

kern36 is a teaching OS for x86-64 PCs. It boots through UEFI, runs protected user
processes (`fork`, `exec`, `wait`, signals), has its own journaling file system and a
shell with about 70 programs. Its system call interface is the same as Linux's, so a
kern36 program is an ordinary static C program. It is compiled with `user/tools/k36-cc`:
the normal `gcc`, but with kern36's own headers and C library instead of Ubuntu's.

Every program in `user/labs/` is compiled automatically and installed as `/bin/NAME` on
the kern36 disk when you run `make run`. In this project you edit `user/labs/bits.c`.

## Getting kern36 and getting fixes

Get your copy once (after installing `git`, see `docs/BUILDING.md`):

```
git clone https://github.com/samtronxindia/kern36-student.git kern36
cd kern36
```

Do all your work in that directory, for every project. When a fix is announced in class or on
Brightspace, save your own work first and then pull:

```
git add -A
git commit -m "my work"
git pull --no-rebase --no-edit
```

Your files are kept. If git reports a conflict it names the file: ask in office hours before
changing anything by hand. Do not post your work anywhere public.

## Part 1: set up, build, boot (about 30-60 minutes the first time)

1. Install the tools as described in `docs/BUILDING.md` (Ubuntu 24.04, Windows with WSL2,
   or macOS with Docker). If you use the course container, `labs/tools/k36-shell` gives you a
   shell with everything installed.
2. In the kern36 directory: `make` then `make run`. A QEMU window opens; the boot
   messages also scroll in your terminal (the serial console). After a few seconds kern36
   asks for a login: user `student` password `student`
   (see `docs/security.md`). Without a window (WSL without WSLg, the container): `make run-term`.
3. Log out with `exit`; stop QEMU by closing the window (or `Ctrl+A` then `X` in `run-term`).

## Part 2: a guided tour (about 30 minutes)

Type these in kern36 and look at the output. Write the answers to the questions in
`labs/lab1/answers.txt` (one line each, after `Qn:`).

| Command | What it shows |
|---|---|
| `ps` | the processes: PID, terminal, CPU time, name. Who is PID 1? |
| `ls /bin`, `ls -l /etc` | the programs and configuration files on the K36FS disk |
| `cat /etc/inittab` | what init (PID 1) starts at boot |
| `uname -a`, `uptime`, `free`, `cpuinfo` | the kernel's view of the machine |
| `forktest`, `pipetest` | small demos of `fork` and `pipe` |
| `crash null`, then `echo $?` | a program that dereferences NULL |

The boot log is in your terminal (scroll up), or boot with `make run-headless` and read
`build/serial.log` (or `$(O)/serial.log` if you build with `O=`). Find the line `sched: policy ...`.

- **Q1.** In `ps`, what is the PID of init?
- **Q2.** Run `crash null`, then `echo $?`. What number is printed? (It is 128 + a signal number.)
- **Q3.** Which signal does the kernel's log line `proc: pid ... killed by ...` name?
- **Q4.** Which scheduling policy does the boot log name?

Notice that after `crash null` the kernel and the shell keep running: the CPU raised a
page fault in *user* mode, and the kernel turned it into a signal for that one process
(limited direct execution, OSTEP chapter 6, coming next week).

## Part 3: `bits` (about 1-2 hours)

Write `user/labs/bits.c` (the skeleton is there; replace every `TODO(lab 1)`):

    bits NUMBER...

Each NUMBER is an unsigned integer in decimal (`12`), octal (`012`), hexadecimal (`0x12`,
`0X12`) or binary (`0b1100`, `0B1100`). For every argument, in order:

1. If it starts with `0b` or `0B`, convert the characters after the prefix with
   `strtoul(digits, &end, 2)`. Otherwise convert the whole argument with
   `strtoul(arg, &end, 0)` (base 0: strtoul recognizes decimal, octal and hex itself).
2. Set `errno = 0` before calling strtoul. If errno is not 0 afterwards, call
   `perror("strtoul")` and skip the argument.
3. If no digit was converted (`end == digits`): print `bits: bad argument: ARG` on
   standard error and skip the argument.
4. If characters are left after the number (`*end != '\0'`): print
   `bits: bad argument: ARG` on standard error, and then **continue with the value
   converted so far** (`123abc` gives an error and the value 123).
5. If the value does not fit in 32 bits (`> 0xffffffff`; `unsigned long` has 64 bits
   on x86-64): print `bits: does not fit in 32 bits: ARG` and skip the argument.
6. Print the value and its bit reversal (bit 0 becomes bit 31, bit 1 becomes bit 30, ...),
   then an empty line:

```
0x1234 = 4660 = 0x00001234 = 0b00000000000000000001001000110100
bitrev = 742916096 = 0x2c480000 = 0b00101100010010000000000000000000

```

That is: the argument exactly as typed, the value in decimal (`%u`), in hex with 8 digits
(`0x%08x`), in binary with exactly 32 digits. All values go to standard output, all error
messages to standard error. With no arguments, print `usage: bits NUMBER...` on standard
error. The exit status is 0 if every argument was valid, 1 otherwise (also for no
arguments).

The skeleton gives you `main`, `print_line` and `complain` (which prints `bits: WHY: ARG`
and remembers the error); you write `print_binary`, `bit_reverse`, `convert` and the usage
check.

### Running it

- On Ubuntu, for a quick test: `gcc -Wall -o /tmp/bits user/labs/bits.c && /tmp/bits 12`
  (the same program runs on Linux).
- In kern36: `make run`, then `bits 12 012 0x12 0b1011`.
- Or compile by hand: `user/tools/k36-cc -o /tmp/bits user/labs/bits.c` (this is what
  `make labprogs` does for every file in `user/labs/`).

## Testing and grading

`make grade PROJECT=1` builds everything, boots kern36 in QEMU without a window, runs the
tests and prints one line per test with what went wrong. It takes about 20 seconds.

| Part | Points |
|---|---|
| `bits`: decimal, octal, hex, binary (8 each) | 32 |
| several arguments; 0 and the largest value | 16 |
| errors: no digits; trailing characters; too large; usage (8 each) | 32 |
| answers Q1-Q4 (5 each) | 20 |

Your program must compile without warnings (`make grade` prints a note if it does not);
the instructor may also run additional tests of the same behaviour.

**Submit** `user/labs/bits.c` and `labs/lab1/answers.txt`.

## Hints and common mistakes

- `(x >> bit) & 1` is the value of one bit of `x`; build the reversed value by shifting
  the result left and OR-ing in the lowest bit of `x`, 32 times.
- Loop exactly 32 times. With 31 iterations everything looks almost right; the test with
  `0b10000000000000000000000000000000` catches it.
- strtoul never sets errno to 0: you must do it before every call.
- Error messages go to **stderr** (`fprintf(stderr, ...)` or `perror`), not stdout.
- `strtoul("09", &end, 0)` converts `0` and stops at `9` (not an octal digit): that is a
  bad argument with the value 0, exactly as the rules say.
- There is no stretch part in this project.
