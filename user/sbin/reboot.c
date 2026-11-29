/* reboot, halt, poweroff - stop or restart the system (one program, three names).
 *   reboot [-f]   halt [-f]   poweroff [-f]
 * Normally asks init (process 1) to do it: SIGTERM = reboot, SIGUSR1 = halt, SIGUSR2 =
 * power off; init then stops all processes, syncs and unmounts. -f skips init: sync and
 * call reboot(2) directly. As a safety net for students running these programs on their
 * own Linux machine, they refuse to do anything unless the kernel is kern36. */
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <signal.h>
#include <unistd.h>
#include <sys/reboot.h>
#include <err.h>
#include <k36.h>

int main(int argc, char **argv) {
    const char *name = strrchr(argv[0], '/');
    name = name ? name + 1 : argv[0];
    int force = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-f") || !strcmp(argv[i], "--force")) force = 1;
        else { fprintf(stderr, "usage: %s [-f]\n", name); return 1; }
    }
    int sig = SIGTERM, cmd = RB_AUTOBOOT;
    if (!strcmp(name, "halt")) { sig = SIGUSR1; cmd = RB_HALT_SYSTEM; }
    else if (!strcmp(name, "poweroff")) { sig = SIGUSR2; cmd = RB_POWER_OFF; }
    if (!k36_is_kern36()) errx(1, "not running on kern36; refusing to %s this machine", name);
    if (geteuid() != 0) errx(1, "must be root");
    if (!force) {
        if (kill(1, sig) == 0) return 0;
        warn("cannot signal init; doing it directly");
    }
    sync();
    reboot(cmd);
    err(1, "reboot");
}
