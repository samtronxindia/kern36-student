/* th_forkstdin: fork() in one thread while another thread is blocked in fgets(stdin) must
 * not wait for input (review finding 5: the library took every stream's lock before
 * forking, stdin's too, which the reader holds while it sleeps in read). The child can
 * still use stdout. */
#include "thlib.h"

static void *getter(void *a) { (void)a; char b[64]; fgets(b, sizeof b, stdin); return 0; }

int main(void) {
    int in[2], rep[2];
    pipe(in);
    pipe(rep);
    fflush(stdout);
    pid_t c = fork();
    if (c == 0) {
        dup2(in[0], 0);
        close(in[0]);
        close(rep[0]);
        pthread_t t;
        pthread_create(&t, 0, getter, 0);
        struct timespec ts = { 0, 50 * 1000000L };
        nanosleep(&ts, 0);
        pid_t g = fork();
        if (g == 0) { printf("  grandchild: stdout works after fork\n"); fflush(stdout); _exit(0); }
        write(rep[1], "F", 1);
        waitpid(g, 0, 0);
        _exit(0);
    }
    close(rep[1]);
    long t0 = now_ms();
    int done = 0, st;
    while (now_ms() - t0 < 2000) {
        if (waitpid(c, &st, WNOHANG) == c) { done = 1; break; }
        struct timespec ts = { 0, 20 * 1000000L };
        nanosleep(&ts, 0);
    }
    if (!done) { write(in[1], "x\n", 2); waitpid(c, &st, 0); }
    char ch = 0;
    read(rep[0], &ch, 1);
    CHECK(done, "fork returned while another thread waited in fgets(stdin) (needed input: %s)", done ? "no" : "YES");
    return th_done("th_forkstdin");
}
