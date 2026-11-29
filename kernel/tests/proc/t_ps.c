#ifndef KFS_KERNEL /* user-space test: empty in the kernel build (see wrap.sh) */
/* Tiny ps(1) over k36_procinfo, for interactive checks (not run by t_init). */
#include "tlib.h"

int main(void) {
    struct k36_procinfo pi;
    tprintf("  PID  PPID  PGID   SID S PRI   CPUms    RSS_K NAME\n");
    for (int i = 0; sc2(SYS_k36_procinfo, i, &pi) == 0; i++)
        tprintf("%5d %5d %5d %5d %c %3d %7lu %8lu %s\n", pi.pid, pi.ppid, pi.pgid, pi.sid, (char)pi.state,
                pi.priority, pi.cpu_ms, pi.rss_bytes >> 10, pi.name);
    return 0;
}
#endif
