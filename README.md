# kern36 (student tree)

kern36 is a small teaching operating system for ECE 3600 Operating Systems at Villanova
University. It boots on x86-64 in the QEMU emulator. The course projects are done in this tree.

## Get it

    git clone https://github.com/samtronxindia/kern36-student.git kern36
    cd kern36

Then follow `docs/BUILDING.md`. Use Ubuntu 24.04: on Windows through WSL2, on a Mac in a UTM
virtual machine (kern36 does not build natively on macOS). Then
start with `labs/lab1/handout.md` (Project 1).

Two pages to keep open while you work: `docs/map.md` (where things are in the source and how
the main paths through the kernel work) and `docs/which-tool.md` (which viewer or command
answers which question).

## Get a fix

When your instructor announces a fix, save your own work first, then pull:

    git add -A
    git commit -m "my work"
    git pull --no-rebase --no-edit

Your files are kept. If git reports a conflict, it names the file: ask in office hours before
changing anything by hand.

## Extra utilities and updates, inside kern36

kern36 has a package manager, `pkg`, that works like `apt` on Ubuntu. Log in as `student`
(password `student`); `sudo` asks for that password.

    sudo pkg update                 # see what is available
    sudo pkg install sed awk make   # optional utilities
    sudo pkg upgrade                # newer versions of what is installed

Optional utilities: `sed`, `awk`, `make`, `wget`, `curl`, `pgrep`, `pkill`, `watch`. They are
not part of the base system, and some do less than their Ubuntu namesakes (for example `make`
has no `%` rules): `man sed`, `man make` and so on say what each one supports.

Two things to know:

- A package stays installed until you remove it (`sudo pkg remove NAME`), as on Ubuntu.
  kern36's system disk is rebuilt by `make fsimage`, and by `make run` after a user program
  changed, and the build puts your installed packages back onto the new disk (it prints
  `packages: kept ...`). `make clean` forgets the installed packages.
- `sudo pkg upgrade` leaves the kernel and the project programs alone ("not changing kernel
  ... held"). That is on purpose: on your machine they are the ones you build yourself. Fixes
  to those reach you with `git pull` (above).

## Your own files inside kern36

Your home directory inside kern36 (`/home/student`, where you are after logging in) is on a
separate disk, the file `home.img` in this folder. It is made the first time you run kern36
and never rebuilt, so a program you write and compile there, with `vi` and `cc`, is still
there after a rebuild, a new kernel, a reboot or `make clean`.

- Only `/home` is kept. Files you create anywhere else inside kern36 (`/tmp`, `/root`,
  `/etc`) are reset when the system disk is rebuilt.
- Shut kern36 down with `sudo halt` rather than closing the window, so the last changes are
  written to the disk.
- `make grade` does not use your home disk: grading always starts from a clean system.
- To start over with an empty home, delete `home.img`. It is not part of git: keep your
  project work in this folder on Ubuntu, where `git commit` saves it.

## Threads

kern36 runs pthreads programs on its one CPU: `pthread_create`, `pthread_join`, mutexes,
condition variables and semaphores (`#include <pthread.h>`, `<semaphore.h>`; nothing extra
on the `cc` command line). One CPU means threads take turns, they never run at the same
instant: races, deadlocks and lock waiting all happen, a speed-up from more threads does not.

    man 7 pthreads                              # what is and is not supported
    demo                                        # lists the demo programs; the thread-* ones use pthreads
    /usr/demo/thread-race                       # two threads lose updates to a shared counter
    lockwatch /usr/demo/thread-prodcons         # watch the mutex and condition variables at work
    ps -L                                       # one line per thread

## Rules

- Do your work in your own copy. Do not post your solutions anywhere public, and do not send
  pull requests to this repository.
- The projects are numbered like the folders: Project 3 is `labs/lab3`, and
  `make grade PROJECT=3` grades it.
- Some kernel files are provided only as compiled objects in `prebuilt/`. That is on purpose.
