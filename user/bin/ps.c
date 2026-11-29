/* ps - list processes (from kern36's k36_procinfo system call).
 *   ps [-e | -A] [-f] [-l] [-u]
 * -u (milestone 4): the default columns plus USER, the name of the process's real uid.
 * Columns: PID, parent, process group, session, state (R running/runnable, S sleeping,
 * Z zombie), scheduler priority, memory (virtual and resident), the controlling terminal
 * (tty1 ... tty4, ? for none), CPU time, command name.
 * On a kernel without k36_procinfo (e.g. Linux) it says so. */
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <err.h>
#include <k36.h>
#include "util.h"

int main(int argc, char **argv) {
    int c, full = 0, lng = 0, usr = 0;
    while ((c = getopt(argc, argv, "eAflau")) != -1) {
        if (c == 'f') full = 1;
        else if (c == 'u') usr = 1;
        else if (c == 'l') lng = 1;
        else if (c == 'e' || c == 'A' || c == 'a') continue;
        else { fprintf(stderr, "usage: ps [-e] [-f] [-l] [-u]\n"); return 1; }
    }
    struct k36_procinfo p;
    if (k36_procinfo(0, &p) < 0 && errno == ENOSYS)
        errx(1, "this kernel has no k36_procinfo system call (ps works on kern36 only)");
    if (lng) printf("S   UID   PID  PPID  PGID   SID PRI    VSZ    RSS TTY          TIME CMD\n");
    else if (full) printf("UID        PID  PPID  PGID   SID C STIME TTY          TIME CMD\n");
    else if (usr) printf("USER       PID TTY          TIME CMD\n");
    else printf("  PID TTY          TIME CMD\n");
    for (int i = 0; k36_procinfo(i, &p) == 0; i++) {
        unsigned long s = (unsigned long)(p.cpu_ms / 1000);
        char t[16];
        snprintf(t, sizeof t, "%02lu:%02lu:%02lu", s / 3600, s / 60 % 60, s % 60);
        char tty[16] = "?";
        if (p.tty > 0) snprintf(tty, sizeof tty, "tty%d", p.tty);
        char name[40];
        snprintf(name, sizeof name, "%s%s", p.name, p.state == 'Z' ? " <defunct>" : "");
        if (lng) {
            printf("%c %5u %5d %5d %5d %5d %3d %6lu %6lu %-8s %8s %s\n", (char)p.state, p.uid, p.pid, p.ppid,
                   p.pgid, p.sid, p.priority, (unsigned long)(p.vm_bytes / 1024), (unsigned long)(p.rss_bytes / 1024),
                   tty, t, name);
        } else if (full) {
            unsigned long st = (unsigned long)(p.start_ms / 1000);
            printf("%-8s %5d %5d %5d %5d 0 %02lu:%02lu %-8s %8s %s\n", user_name(p.uid), p.pid, p.ppid, p.pgid,
                   p.sid, st / 3600 % 24, st / 60 % 60, tty, t, name);
        } else if (usr) {
            printf("%-8s %5d %-8s %8s %s\n", user_name(p.uid), p.pid, tty, t, name);
        } else {
            printf("%5d %-8s %8s %s\n", p.pid, tty, t, name);
        }
    }
    return 0;
}
