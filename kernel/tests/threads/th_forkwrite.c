/* th_forkwrite: fork() in one thread while another holds stdout's lock, blocked in write()
 * to a full pipe. fork waits for that stream (it is in the middle of an update), and must
 * SLEEP while it waits: review 2, finding 3: it polled every millisecond. The number of
 * system calls the forking thread made while it waited (k36_syscount, lab 3's counter:
 * the instructor tree has it; where it returns an error the check is skipped) and the
 * child's CPU time (wait4's rusage) show which. */
#include "thlib.h"
#include <sys/resource.h>
#include <k36_labs.h>

static char big[256 * 1024];
static void *writer(void *a) { (void)a; fwrite(big, 1, sizeof big, stdout); fflush(stdout); return 0; }
static void msleep(long ms) { struct timespec t = { ms / 1000, ms % 1000 * 1000000L }; nanosleep(&t, 0); }

int main(void) {
    int p[2];
    pipe(p);
    memset(big, 'x', sizeof big);
    fflush(stdout);
    pid_t c = fork();
    if (c == 0) {
        dup2(p[1], 1);
        close(p[0]);
        close(p[1]);
        pthread_t t;
        pthread_create(&t, 0, writer, 0);
        msleep(100);                            /* the writer is blocked: the pipe is full */
        long n0 = raw(SYS_k36_syscount, 0, 0, 0, 0, 0, 0);
        pid_t g = fork();                       /* waits for stdout's lock */
        if (g == 0) _exit(0);
        long n1 = raw(SYS_k36_syscount, 0, 0, 0, 0, 0, 0);
        waitpid(g, 0, 0);
        pthread_join(t, 0);
        _exit(n0 < 0 || n1 < 0 ? 200 : n1 - n0 > 199 ? 199 : (int)(n1 - n0));
    }
    close(p[1]);
    msleep(1500);
    char b[4096];
    long tot = 0;
    ssize_t n;
    while ((n = read(p[0], b, sizeof b)) > 0) tot += n;
    int st;
    struct rusage ru;
    memset(&ru, 0, sizeof ru);
    wait4(c, &st, 0, &ru);
    long cpu_ms = ru.ru_utime.tv_sec * 1000 + ru.ru_utime.tv_usec / 1000 + ru.ru_stime.tv_sec * 1000 +
                  ru.ru_stime.tv_usec / 1000;
    NOTE("drained %ld bytes; the process used %ld ms of CPU while fork waited 1.5 s", tot, cpu_ms);
    CHECK(WIFEXITED(st) && tot >= (long)sizeof big, "the child ended normally: %#x", st);
    int calls = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
    if (calls == 200) NOTE("k36_syscount not available: system call count not checked");
    else CHECK(calls < 20, "fork sleeps while it waits for a stream lock: %d%s system calls in 1.5 s", calls,
               calls == 199 ? " or more" : "");
    CHECK(cpu_ms < 30, "fork uses little CPU while it waits (%ld ms in 1.5 s)", cpu_ms);
    return th_done("th_forkwrite");
}
