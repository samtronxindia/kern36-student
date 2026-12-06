/* th_sigpipe: SIGPIPE is the WRITING thread's signal (as on Linux). A thread that blocks
 * SIGPIPE and writes to a pipe nobody reads gets EPIPE and the process lives, even though
 * another thread does not block SIGPIPE (review finding 6: it was routed to that other
 * thread, whose default action killed the process). The same for a socket would need the
 * network; the pipe is the case students meet. A thread that does not block it is killed
 * with the whole process (status SIGPIPE). */
#include "thlib.h"

static volatile int wr_ret = 123, wr_errno;
static void *writer(void *a) {
    (void)a;
    sigset_t s;
    sigemptyset(&s);
    sigaddset(&s, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &s, 0);
    int p[2];
    pipe(p);
    close(p[0]);
    wr_ret = (int)write(p[1], "x", 1);
    wr_errno = errno;
    return 0;
}
static void *plain_writer(void *a) {
    (void)a;
    int p[2];
    pipe(p);
    close(p[0]);
    write(p[1], "x", 1);
    return 0;
}

int main(void) {
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        pthread_t t;
        pthread_create(&t, 0, writer, 0);
        pthread_join(t, 0);
        _exit(wr_ret == -1 && wr_errno == EPIPE ? 0 : 1);
    }
    int st;
    waitpid(pid, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0,
          "a thread that blocks SIGPIPE gets EPIPE and the process lives: status %#x", st);
    fflush(stdout);
    pid = fork();
    if (pid == 0) {
        sigset_t s;                                 /* main blocks it, the writer does not */
        sigemptyset(&s);
        sigaddset(&s, SIGPIPE);
        pthread_t t;
        pthread_create(&t, 0, plain_writer, 0);
        pthread_sigmask(SIG_BLOCK, &s, 0);
        pthread_join(t, 0);
        _exit(0);
    }
    waitpid(pid, &st, 0);
    CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGPIPE, "a writer that does not block SIGPIPE dies of it: %#x", st);
    return th_done("th_sigpipe");
}
