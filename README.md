# kern36 (student tree)

kern36 is a small teaching operating system for ECE 3600 Operating Systems at Villanova
University. It boots on x86-64 in the QEMU emulator. The course projects are done in this tree.

## Get it

    git clone https://github.com/samtronxindia/kern36-student.git kern36
    cd kern36

Then follow `docs/BUILDING.md`. Use Ubuntu 24.04: on Windows through WSL2, on a Mac in a UTM
virtual machine (kern36 does not build natively on macOS). Then
start with `labs/lab1/handout.md` (Project 1).

## Get a fix

When your instructor announces a fix, save your own work first, then pull:

    git add -A
    git commit -m "my work"
    git pull --no-rebase --no-edit

Your files are kept. If git reports a conflict, it names the file: ask in office hours before
changing anything by hand.

## Rules

- Do your work in your own copy. Do not post your solutions anywhere public, and do not send
  pull requests to this repository.
- The projects are numbered like the folders: Project 3 is `labs/lab3`, and
  `make grade PROJECT=3` grades it.
- Some kernel files are provided only as compiled objects in `prebuilt/`. That is on purpose.
