/* countin - lab 2 test helper: reads standard input to end-of-file and prints
 * "lines=N bytes=M sum=S" (S: sum of all bytes modulo 2^32). */
#include <stdio.h>
#include <unistd.h>
int main(void) {
    unsigned char buf[4096];
    unsigned long lines = 0, bytes = 0;
    unsigned int sum = 0;
    ssize_t n;
    while ((n = read(0, buf, sizeof buf)) > 0) {
        for (ssize_t i = 0; i < n; i++) {
            sum += buf[i];
            if (buf[i] == '\n') lines++;
        }
        bytes += (unsigned long)n;
    }
    printf("lines=%lu bytes=%lu sum=%u\n", lines, bytes, sum);
    return 0;
}
