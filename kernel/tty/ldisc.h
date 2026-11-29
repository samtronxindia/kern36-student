/* The terminal line discipline: turns a stream of input bytes (key presses, serial bytes)
 * into what read() returns, according to a struct termios, and post-processes output.
 *
 * Pure code: no locking, no sleeping, no hardware. The terminal driver (tty.c) calls these
 * with interrupts disabled and supplies two callbacks: `out` to show bytes on the terminal
 * (echo) and `sig` to send a signal to the foreground process group. That keeps it testable
 * on the host (kernel/tests/io/host/) and readable as a unit.
 *
 * Canonical mode (ICANON): input is collected in an edit buffer where ERASE, KILL, WERASE
 * work; NL, EOL, EOL2 or EOF complete the line, which then moves to the read queue as one
 * "line record". read() never returns more than one line; a line completed by EOF with no
 * characters is an end-of-file record (read() returns 0).
 * Non-canonical mode: every byte goes to the read queue at once; VMIN/VTIME are applied by
 * the reader (tty.c), not here. */
#ifndef KERNEL_TTY_LDISC_H
#define KERNEL_TTY_LDISC_H
#include <stddef.h>
#include <stdint.h>
#include <kernel/uapi_io.h>

#define LD_BUF   4096   /* read queue and edit buffer size (Linux N_TTY_BUF_SIZE) */
#define LD_LINES 256    /* completed lines that may wait in the read queue */

struct ldisc {
    struct k_termios t;
    /* read queue: bytes that read() may return */
    uint8_t rq[LD_BUF];
    uint32_t rq_head, rq_count;
    /* canonical mode: lengths of the complete lines in rq, oldest first */
    uint16_t lines[LD_LINES];
    uint32_t lines_head, lines_count;
    /* canonical mode: the line being edited */
    uint8_t edit[LD_BUF];
    uint32_t edit_len;
    int lnext;                 /* the previous byte was VLNEXT: take this one literally */
    /* output column, for erasing tabs; edit_col: column where the edit line started */
    uint32_t column, edit_col;
    void (*out)(void *ctx, const char *s, size_t n);
    void (*sig)(void *ctx, int sig);
    void *ctx;
};

/* Default (Linux) settings: ICRNL IXON / OPOST ONLCR / B38400 CS8 CREAD HUPCL /
 * ISIG ICANON ECHO ECHOE ECHOK ECHOCTL ECHOKE IEXTEN, ^C ^\ DEL ^U ^D ... */
void ldisc_init(struct ldisc *ld, void (*out)(void *, const char *, size_t),
                void (*sig)(void *, int), void *ctx);
void ldisc_default_termios(struct k_termios *t);

/* One input byte (from the keyboard or the serial port). */
void ldisc_receive(struct ldisc *ld, uint8_t c);

/* Copy up to cap bytes for read(): in canonical mode at most one line. Returns the count;
 * *eof is set when an end-of-file record was consumed (the count is then 0). */
size_t ldisc_read(struct ldisc *ld, uint8_t *buf, size_t cap, int *eof);
/* 1 if read() would not block in canonical mode (a line or EOF is queued), or if any byte is
 * queued in non-canonical mode. */
int ldisc_readable(const struct ldisc *ld);
uint32_t ldisc_queued(const struct ldisc *ld);  /* FIONREAD */

/* Output post-processing (OPOST, ONLCR, OCRNL, ONOCR, ONLRET) of program output and echo;
 * the result goes to ld->out. */
void ldisc_write(struct ldisc *ld, const uint8_t *s, size_t n);

/* New settings (TCSETS*). Switching ICANON moves pending input between the edit buffer and
 * the read queue so nothing typed is lost. */
void ldisc_set_termios(struct ldisc *ld, const struct k_termios *t);
void ldisc_flush_input(struct ldisc *ld);
#endif
