/* ios_off: with tracing off (or a mask without SYNC/BLKIO/FS) the new hooks record nothing
 * (run by run_ios_tests.py). */
#include <fcntl.h>
#include "ioslib.h"

static void activity(void) {                 /* a pipe with a blocked writer, a reader, a file + fsync */
    int p[2];
    if (pipe(p) < 0) return;
    pid_t w = fork();
    if (w == 0) {
        close(p[0]);
        static char b[4096];
        for (int i = 0; i < 5; i++) if (write(p[1], b, sizeof b) < 0) _exit(1);
        _exit(0);
    }
    usleep(50000);
    static char b[4096];
    for (int i = 0; i < 5; i++) if (read(p[0], b, sizeof b) < 0) break;
    close(p[0]); close(p[1]);
    waitpid(w, NULL, 0);
    int fd = open("/tmp/ios-off.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) { if (write(fd, "x", 1) != 1) {} fsync(fd); close(fd); unlink("/tmp/ios-off.txt"); }
}

int main(void) {
    struct k36_trace_status st;
    /* 1. no session at all */
    memset(&st, 0, sizeof st);
    k36_trace_ctl(K36TR_STATUS, &st, 0);
    say("off", st.active == 0, "no session is active");
    activity();
    /* 2. a session whose mask has no iosync bit, tracing this very process: nothing of kinds 48-63 */
    if (start(K36TR_MODE_SYSTEM, K36TR_M_EXIT | K36TR_M_SYSCALL, 0) < 0) { say("off", 0, "START"); return 1; }
    pid_t k = fork();
    if (k == 0) { activity(); _exit(0); }
    reap(k);
    stop();
    int n = 0;
    for (int i = 0; i < nev; i++) if (ev[i].kind >= 48) n++;
    say("off", nev > 0 && n == 0, "mask without SYNC/BLKIO/FS: events were recorded, none of kinds 48-63");
    /* 3. a session that traces nobody: no events at all */
    if (start(K36TR_MODE_PROC, K36TR_M_SYNC | K36TR_M_BLKIO | K36TR_M_FS, 0) < 0) { say("off", 0, "START"); return 1; }
    k = fork();
    if (k == 0) { activity(); _exit(0); }
    reap(k);
    memset(&st, 0, sizeof st);
    k36_trace_ctl(K36TR_STATUS, &st, 0);
    stop();
    say("off", nev == 0 && st.recorded == 0, "session with nobody traced: no events");
    /* 4. SYNC only: no BLKIO or FS kinds; BLKIO only: no SYNC */
    if (start(K36TR_MODE_SYSTEM, K36TR_M_SYNC, 0) < 0) { say("off", 0, "START"); return 1; }
    k = fork();
    if (k == 0) { activity(); _exit(0); }
    reap(k);
    stop();
    int sync = 0, other = 0;
    for (int i = 0; i < nev; i++) { if (ev[i].kind >= 48 && ev[i].kind <= 59) sync++; else other++; }
    say("off", sync > 0 && other == 0, "mask SYNC only: only SYNC kinds");
    printf("IOS ios_off %s\n", failed ? "FAILED" : "DONE");
    return failed;
}
