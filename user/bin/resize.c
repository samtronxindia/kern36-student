/* resize - tell kern36 how big the terminal is, so that vi, less, top ... fit it.
 *   resize              ask the terminal, set the size and print it
 *   resize ROWS COLS    set this size without asking
 *   resize -q           ask, print nothing, never complain (for /etc/profile)
 * A serial line carries characters only: nothing tells kern36 the size of the terminal at the
 * other end, or that it changed. So: move the cursor far past the bottom right corner (the
 * terminal stops it at the last row and column), ask where it is (ESC [ 6 n), and read the
 * answer, ESC [ ROW ; COLUMN R. xterm's resize(1) does the same.
 * If the latest key came from a keyboard, the user is at kern36's own screen, whose size the
 * kernel knows: then the size is set back to that. Exit status 0; 1 if the size is not known
 * (it is left as it was); 2 for bad usage. */
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>
#include <sys/ioctl.h>

#define WAIT_MS 1000    /* a terminal behind a slow network connection still makes this */

/* The next byte of the answer, or -1 if none comes in time. */
static int next(void) {
    struct pollfd p = { 0, POLLIN, 0 };
    unsigned char c;
    return poll(&p, 1, WAIT_MS) > 0 && read(0, &c, 1) == 1 ? c : -1;
}

static int ask(int *rows, int *cols) {
    static const char q[] = "\x1b" "7\x1b[999;999H\x1b[6n\x1b" "8";
    struct termios old, raw;
    if (tcgetattr(0, &old) < 0) return -1;
    raw = old;
    raw.c_lflag &= ~(tcflag_t)(ICANON | ECHO);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(0, TCSANOW, &raw) < 0) return -1;
    int r = -1, state = 0, v[2] = { 0, 0 }, c;
    if (write(1, q, sizeof q - 1) == (ssize_t)(sizeof q - 1))
        while (r < 0 && (c = next()) >= 0) {
            if (c == 0x1b) { state = 1; v[0] = v[1] = 0; }
            else if (state == 1) state = c == '[' ? 2 : 0;
            else if (state >= 2 && c >= '0' && c <= '9' && v[state - 2] < 1000) v[state - 2] = v[state - 2] * 10 + c - '0';
            else if (state == 2 && c == ';') state = 3;
            else if (state == 3 && c == 'R') r = 0;
            else state = 0;
        }
    tcsetattr(0, TCSANOW, &old);
    *rows = v[0];
    *cols = v[1];
    return r;
}

int main(int argc, char **argv) {
    int quiet = argc == 2 && !strcmp(argv[1], "-q"), rows = 0, cols = 0, serial = 0;
    struct winsize ws;
    memset(&ws, 0, sizeof ws);
    if (argc == 3) {
        rows = atoi(argv[1]);
        cols = atoi(argv[2]);
    }
    if ((argc == 3 && (rows < 1 || cols < 1 || rows > 999 || cols > 999)) || argc > 3 || (argc == 2 && !quiet)) {
        fprintf(stderr, "usage: resize [-q] | resize ROWS COLS\n");
        return 2;
    }
    if (!isatty(0) || !isatty(1)) {
        if (!quiet) fprintf(stderr, "resize: standard input and output must be the terminal\n");
        return 1;
    }
    if (argc != 3) {
        /* An older kernel cannot say where the input came from: ask only if told to. */
        if (ioctl(0, TIOCK36SERIAL, &serial) < 0) serial = !quiet;
        if (serial && (ask(&rows, &cols) < 0 || rows < 1 || cols < 1)) {
            if (!quiet) fprintf(stderr, "resize: the terminal did not answer; give the size: resize ROWS COLS\n");
            return 1;
        }
    }
    ws.ws_row = (unsigned short)rows;     /* 0 by 0: the size of kern36's own screen */
    ws.ws_col = (unsigned short)cols;
    if (ioctl(0, TIOCSWINSZ, &ws) < 0 || ioctl(0, TIOCGWINSZ, &ws) < 0) {
        if (!quiet) perror("resize");
        return 1;
    }
    if (!quiet) printf("%d rows, %d columns\n", ws.ws_row, ws.ws_col);
    return 0;
}
