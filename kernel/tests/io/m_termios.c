/* musl termios conformance: tcgetattr/tcsetattr/cfmakeraw/tcgetpgrp/ioctl on the console. */
#include "m_common.h"
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    struct termios t, raw, back;
    CHECK(tcgetattr(0, &t) == 0, "musl tcgetattr");
    CHECK((t.c_lflag & ICANON) && (t.c_lflag & ECHO) && t.c_cc[VEOF] == 4, "musl termios defaults");
    raw = t;
    cfmakeraw(&raw);
    CHECK(tcsetattr(0, TCSANOW, &raw) == 0, "musl tcsetattr raw");
    CHECK(tcgetattr(0, &back) == 0 && !(back.c_lflag & (ICANON | ECHO | ISIG)) && !(back.c_oflag & OPOST),
          "musl raw mode read back");
    CHECK(tcsetattr(0, TCSAFLUSH, &t) == 0, "musl tcsetattr TCSAFLUSH restore");
    CHECK(tcgetattr(0, &back) == 0 && (back.c_lflag & ICANON), "musl canonical restored");
    CHECK(tcflush(0, TCIFLUSH) == 0 && tcdrain(1) == 0, "musl tcflush/tcdrain");
    CHECK(tcgetpgrp(0) == getpgrp(), "musl tcgetpgrp");
    struct winsize ws;
    CHECK(ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0, "musl TIOCGWINSZ");
    CHECK(cfgetospeed(&t) == B38400, "musl cfgetospeed B38400");
    CHECK(tcgetsid(0) > 0, "musl tcgetsid");
    printf("m_termios: %d failures\n", fails);
    return fails != 0;
}
