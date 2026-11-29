/* exit7 - lab 2 test helper: reads (and discards) standard input, exits with status 7. */
#include <unistd.h>
int main(void) {
    char buf[512];
    while (read(0, buf, sizeof buf) > 0)
        ;
    return 7;
}
