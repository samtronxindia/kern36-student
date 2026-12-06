/* mt_spawn: musl's posix_spawn and system(), which use clone(CLONE_VM|CLONE_VFORK): the
 * child runs in the parent's memory until it calls exec, and the parent waits for that.
 * Built with musl-gcc -static, like mt_pthread. */
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

extern char **environ;

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "child")) return 7;
    int fails = 0;
    pid_t pid;
    char *av[] = { argv[0], "child", 0 };
    int r = posix_spawn(&pid, argv[0], 0, 0, av, environ);
    int st = 0;
    if (r == 0) waitpid(pid, &st, 0);
    if (r != 0 || !WIFEXITED(st) || WEXITSTATUS(st) != 7) { printf("  FAIL posix_spawn r=%d status %#x\n", r, st); fails++; }
    r = system("exit 3");
    if (!WIFEXITED(r) || WEXITSTATUS(r) != 3) { printf("  FAIL system: %#x\n", r); fails++; }
    printf("mt_spawn: %s (posix_spawn and system through clone(CLONE_VM|CLONE_VFORK))\n", fails ? "FAILED" : "ok");
    return fails != 0;
}
