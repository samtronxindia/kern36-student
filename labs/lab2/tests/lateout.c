/* lateout - lab 2 test helper: sleeps 300 ms, prints "late output", exits with status 3. */
#include <stdio.h>
#include <time.h>
int main(void) {
    struct timespec t = { 0, 300 * 1000000L };
    nanosleep(&t, 0);
    printf("late output\n");
    return 3;
}
