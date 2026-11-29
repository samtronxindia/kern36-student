# Project 2: Processes and pipes

ECE 3600 Operating Systems. Follows lecture L02, *The Process API* (OSTEP chapter 5:
`fork`, `exec`, `wait`; section 5.4 on why fork and exec are separate, and pipes).

## Goals

- Use `fork`, `pipe`, `dup2`, `close`, `execlp` and `waitpid` the way a shell does.
- Understand file descriptors: a per-process table of numbers that refer to open files
  and pipe ends, which `fork` copies and `exec` keeps.
- See (and avoid) the two classic pipe bugs: deadlock and a reader that never gets
  end-of-file.

## Background: descriptors across fork, dup2 and exec

Every process has a descriptor table; 0, 1 and 2 are standard input, output and error.
`pipe(fd)` creates a pipe and puts its **read end** in `fd[0]` and its **write end** in
`fd[1]`. `fork` copies the whole table: both processes now refer to the same pipe ends.
`dup2(old, new)` makes `new` refer to whatever `old` refers to. `exec` replaces the
program but keeps the table. A pipe's reader sees end-of-file only when **every** write
end in **every** process is closed. A kern36 pipe holds 16 KiB; a writer blocks when it is
full until somebody reads.

`pipe ls wc`, step by step (the shell runs this; `ls` and `wc` are the commands):

```
1. after pipe(fd):           parent: 0 1 2 | 3 = read end, 4 = write end

2. after fork() #1:          parent: 0 1 2 3(R) 4(W)
                             child1: 0 1 2 3(R) 4(W)            (a copy of the table)

3. in child1:  dup2(4, 1)    child1: 0 1=W 2 3(R) 4(W)          (stdout is now the pipe)
               close(3), close(4)
                             child1: 0 1=W 2                    ...then execlp("ls")

4. after fork() #2:          child2: 0 1 2 3(R) 4(W)
   in child2:  dup2(3, 0), close(3), close(4)
                             child2: 0=R 1 2                    ...then execlp("wc")

5. parent: close(3), close(4)
                             parent: 0 1 2                      ...then waitpid x 2

   ls --(fd 1)--> [ pipe ] --(fd 0)--> wc --(fd 1)--> terminal
```

When `ls` exits, the last write end closes and `wc` reads end-of-file, prints its counts
and exits. If the parent (or `wc` itself!) still had fd 4 open, `wc` would wait forever.

## Your task (core, 100 points)

Edit **`user/labs/pipe.c`**: write `run_child()` and `main()` (the `TODO(lab 2)` comments
have the pseudo-code from the lecture).

    pipe cmd1 cmd2

runs `cmd1 | cmd2`. cmd1 and cmd2 are single words (no arguments), found along `$PATH`
(that is what `execlp` does). Rules:

1. Wrong number of arguments: `usage: pipe cmd1 cmd2` on standard error, exit status 1.
2. Create the pipe, fork **both** children, and only then wait. In child 1, standard
   output goes into the pipe; in child 2, standard input comes from it. Each child closes
   **both** pipe descriptors after `dup2`, then `execlp(cmd, cmd, (char *)NULL)`.
3. If `execlp` fails, the child prints `pipe: CMD: <strerror(errno)>` on standard error
   (e.g. `pipe: nosuchcmd: No such file or directory`) and calls `_exit(127)`.
4. The parent closes both pipe ends, waits for both children with `waitpid`, and exits with
   **cmd2's** exit status (`shell_status()`, given, converts a wait status: `WEXITSTATUS`,
   or 128 + the signal number), just like `$?` after a shell pipeline.

### Steps

1. Read the given parts of `pipe.c` and the diagram above.
2. Write `run_child()`; then `main()`. Compile and test on Ubuntu first if you like:
   `gcc -Wall -o /tmp/pipe user/labs/pipe.c && /tmp/pipe ls wc` must print what `ls | wc`
   prints.
3. In kern36 (`make run`): `pipe ls wc`, `pipe date cat`, `pipe yes head`,
   `pipe nosuchcmd wc; echo $?`, `pipe ls nosuchcmd; echo $?`.
4. `make grade PROJECT=2`.

## Testing and grading

`make grade PROJECT=2` (about 20 s) runs, inside kern36, with a 10-second limit per command:

| Test | Points |
|---|---|
| `pipe ls wc` prints the same as `ls \| wc` | 15 |
| 240 000 bytes through the pipe (more than it holds): all arrive, no deadlock | 20 |
| `pipe bigout readone`: the reader stops after one line; the writer must not hang | 15 |
| `pipe` waits for both children | 10 |
| exit status = cmd2's status | 10 |
| unknown commands: message, 127, the child does not continue | 15 |
| the commands see only descriptors 0, 1, 2 | 10 |
| usage message | 5 |

The helper programs `bigout`, `countin`, `lateout`, `exit7`, `fdcheck` and `readone` are in
`labs/lab2/tests/`; a test that hangs is killed and reported with a hint.

Every test also checks that `pipe` did the work itself: the kernel counts the system calls
of each process the test starts, and `pipe` must call `pipe()` once and `fork()` twice,
and neither it nor its children may run a shell. Handing the work to the shell (building
the string `"cmd1 | cmd2"` for `sh -c`, `system()`, `popen()`) passes no test. The same
holds for the stretch: `tsh` must create the pipes itself (at least one per `|`).

**Submit** `user/labs/pipe.c` (and `user/labs/tsh.c` if you did the stretch part).

## Hints and common mistakes

- **Deadlock 1:** waiting for child 1 before forking child 2. `bigout` writes 240 KB; the
  pipe holds 16 KiB; nobody reads; `bigout` blocks forever; so does your `waitpid`.
- **Deadlock 2:** a write end left open (in the parent, or in child 2 because it inherited
  it): the reader never sees end-of-file. Close both ends everywhere they are not used.
- **Read end left open:** if the reader exits early, the writer gets `SIGPIPE` only when
  no read end is left anywhere; otherwise it blocks forever.
- After a failed `execlp` the child is still a copy of the parent: if it does not `_exit`,
  it goes on running *your* `main` (and forks again...).
- `execlp`'s argument list ends with `(char *)NULL`, and `argv[0]` is the command name
  again: `execlp(cmd, cmd, (char *)NULL)`.
- `wait(0)` twice works too, but then you do not know which status is cmd2's: use
  `waitpid(pid2, &status2, 0)`.

## Stretch (bonus 20): pipes in a shell

`user/labs/tsh.c` is a tiny teaching shell (about 200 lines: read a line, split it into
words, `fork` + `execvp` + `waitpid`, builtins `cd` and `exit`). Run it with `tsh` in
kern36. It already splits a line at every `|` word into commands (`split_pipeline`);
write `run_pipeline()` so that

    tsh> echo hello world | tr a-z A-Z          (two stages: 10 bonus points)
    tsh> ls / | sort | head -n 2 | wc -l         (any number of stages: 10 more)

work, with the status of the last command as the pipeline's status. Hint: keep the read end
of the previous pipe in a variable; command *i* reads from it and writes into a new pipe
(except the last command); the parent closes each end as soon as the children that need it
have been forked, and waits for all children at the end.
