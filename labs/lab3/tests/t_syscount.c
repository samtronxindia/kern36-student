/* t_syscount - lab 3 stretch test: prints "first=C0 after10=C1 child=CC parent=CP". */
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>
#include <k36_labs.h>

int main(void) {
    long c0 = k36_syscount();
    for (int i = 0; i < 10; i++)
        getpid();
    long c1 = k36_syscount();
    int fd[2];
    pipe(fd);
    pid_t pid = fork();
    if (pid == 0) {
        long cc = k36_syscount();         /* the child's very first system call */
        write(fd[1], &cc, sizeof cc);
        _exit(0);
    }
    long cc = -1;
    read(fd[0], &cc, sizeof cc);
    waitpid(pid, 0, 0);
    long cp = k36_syscount();
    printf("first=%ld after10=%ld child=%ld parent=%ld\n", c0, c1, cc, cp);
    return 0;
}
