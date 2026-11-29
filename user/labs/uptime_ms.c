/* uptime_ms - lab 3 worked example, place 5 of 5: a program that uses the new system call.
 * Prints how long kern36 has been running, measured by the kernel's timer ticks. */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <k36_labs.h>

int main(void) {
    long ms = k36_uptime_ms();
    if (ms < 0) {
        printf("uptime_ms: k36_uptime_ms failed: %s\n", strerror(errno));
        return 1;
    }
    printf("kern36 has been up for %ld.%03ld seconds\n", ms / 1000, ms % 1000);
    return 0;
}
