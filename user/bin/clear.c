/* clear - clear the terminal screen (ANSI: cursor home, erase display). */
#include <unistd.h>

int main(void) {
    static const char seq[] = "\x1b[H\x1b[2J\x1b[3J";
    return write(1, seq, sizeof seq - 1) < 0;
}
