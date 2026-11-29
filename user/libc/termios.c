/* termios.c - terminal attributes through the TCGETS/TCSETS* ioctls. */
#include <termios.h>
#include <sys/ioctl.h>
#include <errno.h>

int tcgetattr(int fd, struct termios *t) { return ioctl(fd, TCGETS, t); }

int tcsetattr(int fd, int action, const struct termios *t) {
    unsigned long req = action == TCSANOW ? TCSETS : action == TCSADRAIN ? TCSETSW :
                        action == TCSAFLUSH ? TCSETSF : 0;
    if (!req) { errno = EINVAL; return -1; }
    return ioctl(fd, req, t);
}

/* Raw mode: bytes are delivered one at a time, unchanged, with no echo and no signals. */
void cfmakeraw(struct termios *t) {
    t->c_iflag &= ~(tcflag_t)(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
    t->c_oflag &= ~(tcflag_t)OPOST;
    t->c_lflag &= ~(tcflag_t)(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
    t->c_cflag &= ~(tcflag_t)(CSIZE | PARENB);
    t->c_cflag |= CS8;
    t->c_cc[VMIN] = 1;
    t->c_cc[VTIME] = 0;
}

speed_t cfgetospeed(const struct termios *t) { return t->c_cflag & CBAUD; }
speed_t cfgetispeed(const struct termios *t) { return t->c_cflag & CBAUD; }
int cfsetospeed(struct termios *t, speed_t s) { t->c_cflag = (t->c_cflag & ~(tcflag_t)CBAUD) | (s & CBAUD); return 0; }
int cfsetispeed(struct termios *t, speed_t s) { return s ? cfsetospeed(t, s) : 0; }
int tcflush(int fd, int q) { return ioctl(fd, TCFLSH, q); }
int tcdrain(int fd) { (void)fd; return 0; } /* output is written synchronously */
