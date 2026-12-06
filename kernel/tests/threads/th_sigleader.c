/* th_sigleader: signals to a process whose main thread has ended (pthread_exit) while one
 * or two other threads go on. kill(pid) names the exited leader; the signal must reach a
 * live thread: SIGINT and SIGKILL end the process (review finding 1: with ONE thread
 * left the signal was posted to the leader's zombie and lost, so even SIGKILL failed). A
 * handler installed before main's pthread_exit runs in a remaining thread. */
#include "thlib.h"
#include <fcntl.h>

static void *sleeper(void *a) { (void)a; for (;;) sleep(10); return 0; }
static int hpipe[2];
static void on_usr1(int s) { (void)s; write(hpipe[1], "h", 1); }

static int wait_ms(pid_t p, int *st, long ms) {
    long t0 = now_ms();
    pid_t w;
    while ((w = waitpid(p, st, WNOHANG)) == 0 && now_ms() - t0 < ms) {
        struct timespec t = { 0, 10 * 1000000L };
        nanosleep(&t, 0);
    }
    return w == p;
}

static pid_t start(int nthreads) {
    fflush(stdout);
    pid_t p = fork();
    if (p == 0) {
        signal(SIGUSR1, on_usr1);
        for (int i = 0; i < nthreads; i++) { pthread_t t; pthread_create(&t, 0, sleeper, 0); }
        pthread_exit(0);
    }
    struct timespec ts = { 0, 100 * 1000000L };
    nanosleep(&ts, 0);
    return p;
}

int main(void) {
    int sigs[3] = { SIGINT, SIGTERM, SIGKILL };
    pipe(hpipe);
    fcntl(hpipe[0], F_SETFL, O_NONBLOCK);
    for (int n = 1; n <= 2; n++) {
        /* a handled signal first: it runs in a remaining thread, the process lives */
        pid_t p = start(n);
        CHECK(kill(p, SIGUSR1) == 0, "kill SIGUSR1");
        char c = 0;
        int st;
        struct timespec t = { 0, 200 * 1000000L };
        nanosleep(&t, 0);
        ssize_t r = read(hpipe[0], &c, 1);
        CHECK(r == 1 && c == 'h', "%d thread(s) left: SIGUSR1's handler ran", n);
        CHECK(waitpid(p, &st, WNOHANG) == 0, "%d thread(s) left: the process lives after a handled signal", n);
        kill(p, SIGKILL);
        if (!wait_ms(p, &st, 2000)) NOTE("process %d is unkillable", p);
        for (int k = 0; k < 3; k++) {
            p = start(n);
            int kr = kill(p, sigs[k]);
            int died = wait_ms(p, &st, 2000);
            CHECK(kr == 0 && died && WIFSIGNALED(st) && WTERMSIG(st) == sigs[k],
                  "main exited, %d thread(s) left: kill(%d) -> %d, process %s (status %#x)", n, sigs[k], kr,
                  died ? "ended" : "STILL ALIVE after 2 s", died ? st : 0);
            if (!died) { kill(p, SIGKILL); if (!wait_ms(p, &st, 1000)) NOTE("process %d is unkillable", p); }
        }
        /* a process group signal (what Ctrl+C sends) */
        fflush(stdout);
        p = fork();
        if (p == 0) {
            setpgid(0, 0);
            for (int i = 0; i < n; i++) { pthread_t t; pthread_create(&t, 0, sleeper, 0); }
            pthread_exit(0);
        }
        struct timespec ts = { 0, 100 * 1000000L };
        nanosleep(&ts, 0);
        kill(-p, SIGINT);
        int died = wait_ms(p, &st, 2000);
        CHECK(died && WIFSIGNALED(st) && WTERMSIG(st) == SIGINT, "%d thread(s) left: SIGINT to the process group: %s",
              n, died ? "ended" : "STILL ALIVE");
        if (!died) { kill(p, SIGKILL); wait_ms(p, &st, 1000); }
    }
    return th_done("th_sigleader");
}
