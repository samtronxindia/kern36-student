/* args - show what a program receives from exec: argc, argv[] and the environment.
 * Try:  args one "two words" 'three'   or   X=1 args $HOME *  */
#include <stdio.h>

int main(int argc, char **argv, char **envp) {
    printf("argc = %d\n", argc);
    for (int i = 0; i < argc; i++) printf("argv[%d] = \"%s\"\n", i, argv[i]);
    printf("argv[%d] = NULL\n", argc);
    int n = 0;
    for (char **e = envp; *e; e++) printf("envp[%d] = \"%s\"\n", n++, *e);
    printf("(%d environment variables)\n", n);
    return 0;
}
