/* hostname - show or set the system's host name.   hostname [NAME]
 * Without an argument it prints the name the kernel reports (the nodename of uname(2));
 * with one it sets it, which only root may do (sethostname(2)). The name lasts until
 * reboot: init sets it from /etc/hostname at boot. */
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <err.h>

int main(int argc, char **argv) {
    if (argc > 2 || (argc == 2 && argv[1][0] == '-' && argv[1][1])) {
        fprintf(stderr, "usage: hostname [NAME]\n");
        return 1;
    }
    if (argc == 2) {
        if (strlen(argv[1]) > 64) errx(1, "'%s': name too long (at most 64 characters)", argv[1]);
        if (sethostname(argv[1], strlen(argv[1])) < 0) err(1, "cannot set the host name");
        return 0;
    }
    char name[HOST_NAME_MAX + 1];
    if (gethostname(name, sizeof name) < 0) err(1, "gethostname");
    puts(name);
    return 0;
}
