/* readone - lab 2 test helper: reads ONE line from standard input, prints it, and exits
 * with status 5 without reading the rest (the writer then gets SIGPIPE, if nobody else
 * still holds the pipe's read end). */
#include <stdio.h>
int main(void) {
    char line[256];
    if (fgets(line, sizeof line, stdin))
        fputs(line, stdout);
    return 5;
}
