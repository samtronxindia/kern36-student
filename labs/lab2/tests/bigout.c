/* bigout - lab 2 test helper: writes 20000 numbered lines (240000 bytes, much more than
 * the 16 KiB a kern36 pipe holds) to standard output, then exits 0. */
#include <stdio.h>
int main(void) {
    for (int i = 0; i < 20000; i++)
        printf("line %06d\n", i);
    return 0;
}
