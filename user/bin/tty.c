/* tty - print the name of the terminal on standard input.   tty [-s]
 * On kern36: /dev/tty1 ... /dev/tty4 for the virtual consoles (switch between them with
 * Alt+F1 ... Alt+F4 or chvt), /dev/console for init's own descriptors. The name comes from
 * ttyname(3), which looks for the character device in /dev with the same device number.
 * -s: print nothing, only the exit status. Exit status: 0 a terminal, 1 not a terminal,
 * 2 bad usage. */
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv) {
    int quiet = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-s")) quiet = 1;
        else { fprintf(stderr, "usage: tty [-s]\n"); return 2; }
    }
    const char *name = ttyname(0);
    if (!quiet) puts(name ? name : "not a tty");
    return name ? 0 : 1;
}
