/* Terminal line discipline. See ldisc.h for the model; the order of the input checks
 * follows POSIX "General Terminal Interface" (XBD chapter 11) and Linux n_tty.c:
 *   1. literal-next   2. input mapping (ISTRIP, IGNCR, ICRNL, INLCR)
 *   3. signals (ISIG: INTR, QUIT, SUSP)   4. canonical editing (ICANON)   5. queue + echo
 * Not implemented: IXON/IXOFF flow control (^S/^Q pass through as data), PARMRK/INPCK
 * (no parity on a virtual line), ECHOPRT, FLUSHO/DISCARD, XCASE, TOSTOP. */
#include "ldisc.h"
#include <kernel/string.h>

#define CC(ld, i) ((ld)->t.c_cc[i])
#define L(ld, f) (((ld)->t.c_lflag & (f)) != 0)
#define I(ld, f) (((ld)->t.c_iflag & (f)) != 0)
#define O(ld, f) (((ld)->t.c_oflag & (f)) != 0)

void ldisc_default_termios(struct k_termios *t) {
    memset(t, 0, sizeof *t);
    t->c_iflag = K_ICRNL | K_IXON;
    t->c_oflag = K_OPOST | K_ONLCR;
    t->c_cflag = K_B38400 | K_CS8 | K_CREAD | K_HUPCL;
    t->c_lflag = K_ISIG | K_ICANON | K_ECHO | K_ECHOE | K_ECHOK | K_ECHOCTL | K_ECHOKE | K_IEXTEN;
    t->c_cc[K_VINTR] = 0x03;    /* ^C */
    t->c_cc[K_VQUIT] = 0x1c;    /* ^\ */
    t->c_cc[K_VERASE] = 0x7f;   /* DEL: what Backspace sends */
    t->c_cc[K_VKILL] = 0x15;    /* ^U */
    t->c_cc[K_VEOF] = 0x04;     /* ^D */
    t->c_cc[K_VTIME] = 0;
    t->c_cc[K_VMIN] = 1;
    t->c_cc[K_VSTART] = 0x11;   /* ^Q */
    t->c_cc[K_VSTOP] = 0x13;    /* ^S */
    t->c_cc[K_VSUSP] = 0x1a;    /* ^Z */
    t->c_cc[K_VREPRINT] = 0x12; /* ^R */
    t->c_cc[K_VDISCARD] = 0x0f; /* ^O */
    t->c_cc[K_VWERASE] = 0x17;  /* ^W */
    t->c_cc[K_VLNEXT] = 0x16;   /* ^V */
}

void ldisc_init(struct ldisc *ld, void (*out)(void *, const char *, size_t),
                void (*sig)(void *, int), void *ctx) {
    memset(ld, 0, sizeof *ld);
    ldisc_default_termios(&ld->t);
    ld->out = out;
    ld->sig = sig;
    ld->ctx = ctx;
}

/* A c_cc entry matches only if it is enabled (_POSIX_VDISABLE is 0 on Linux). */
static int is_cc(const struct ldisc *ld, uint8_t c, int idx) {
    return CC(ld, idx) != 0 && c == CC(ld, idx);
}

/* ---- output ------------------------------------------------------------------------- */

/* Small staging buffer so the device sees a few large writes instead of one per byte. */
struct obuf { struct ldisc *ld; char b[128]; size_t n; };
static void ob_flush(struct obuf *o) {
    if (o->n && o->ld->out) o->ld->out(o->ld->ctx, o->b, o->n);
    o->n = 0;
}
static void ob_put(struct obuf *o, char c) {
    if (o->n == sizeof o->b) ob_flush(o);
    o->b[o->n++] = c;
}

/* One byte of output through OPOST, tracking the cursor column. */
static void opost_byte(struct ldisc *ld, struct obuf *o, uint8_t c) {
    if (O(ld, K_OPOST)) {
        if (c == '\n') {
            if (O(ld, K_ONLCR)) { ob_put(o, '\r'); ld->column = 0; }
            else if (O(ld, K_ONLRET)) ld->column = 0;
            ob_put(o, '\n');
            return;
        }
        if (c == '\r') {
            if (O(ld, K_ONOCR) && ld->column == 0) return;
            if (O(ld, K_OCRNL)) {
                ob_put(o, '\n');
                if (O(ld, K_ONLRET)) ld->column = 0;
                return;
            }
            ld->column = 0;
            ob_put(o, '\r');
            return;
        }
    } else if (c == '\r') {
        ld->column = 0;
    }
    if (c == '\t') ld->column = (ld->column | 7) + 1;
    else if (c == '\b') { if (ld->column) ld->column--; }
    else if (c >= 0x20 && c != 0x7f && (c & 0xc0) != 0x80) ld->column++; /* UTF-8: lead bytes */
    ob_put(o, (char)c);
}

void ldisc_write(struct ldisc *ld, const uint8_t *s, size_t n) {
    struct obuf o = { ld, { 0 }, 0 };
    for (size_t i = 0; i < n; i++) opost_byte(ld, &o, s[i]);
    ob_flush(&o);
}

/* A control character as echoed with ECHOCTL ("^C"); TAB and NL are shown as themselves. */
static int echoed_as_ctl(const struct ldisc *ld, uint8_t c) {
    return L(ld, K_ECHOCTL) && (c < 0x20 || c == 0x7f) && c != '\t' && c != '\n';
}

static void echo_byte(struct ldisc *ld, struct obuf *o, uint8_t c) {
    if (echoed_as_ctl(ld, c)) {
        opost_byte(ld, o, '^');
        opost_byte(ld, o, c == 0x7f ? '?' : (uint8_t)(c ^ 0x40));
    } else {
        opost_byte(ld, o, c);
    }
}

static void echo_str(struct ldisc *ld, struct obuf *o, const char *s) {
    while (*s) opost_byte(ld, o, (uint8_t)*s++);
}

/* ---- read queue -------------------------------------------------------------------- */

static int rq_put(struct ldisc *ld, uint8_t c) {
    if (ld->rq_count >= LD_BUF) return 0;
    ld->rq[(ld->rq_head + ld->rq_count) % LD_BUF] = c;
    ld->rq_count++;
    return 1;
}

/* Move the edit buffer to the read queue as one line record (len may be 0: EOF). */
static void commit_line(struct ldisc *ld) {
    if (ld->lines_count >= LD_LINES || ld->rq_count + ld->edit_len > LD_BUF) {
        ld->edit_len = 0;      /* reader is not keeping up: drop the line (Linux beeps) */
        return;
    }
    for (uint32_t i = 0; i < ld->edit_len; i++) rq_put(ld, ld->edit[i]);
    ld->lines[(ld->lines_head + ld->lines_count) % LD_LINES] = (uint16_t)ld->edit_len;
    ld->lines_count++;
    ld->edit_len = 0;
}

void ldisc_flush_input(struct ldisc *ld) {
    ld->rq_head = ld->rq_count = 0;
    ld->lines_head = ld->lines_count = 0;
    ld->edit_len = 0;
    ld->lnext = 0;
}

int ldisc_readable(const struct ldisc *ld) {
    return L(ld, K_ICANON) ? ld->lines_count > 0 : ld->rq_count > 0;
}

uint32_t ldisc_queued(const struct ldisc *ld) { return ld->rq_count; }

size_t ldisc_read(struct ldisc *ld, uint8_t *buf, size_t cap, int *eof) {
    *eof = 0;
    size_t n = ld->rq_count;
    if (L(ld, K_ICANON)) {
        if (!ld->lines_count) return 0;
        uint16_t *len = &ld->lines[ld->lines_head];
        if (*len == 0) {                       /* EOF record */
            ld->lines_head = (ld->lines_head + 1) % LD_LINES;
            ld->lines_count--;
            *eof = 1;
            return 0;
        }
        n = *len;
    }
    if (n > cap) n = cap;
    for (size_t i = 0; i < n; i++) buf[i] = ld->rq[(ld->rq_head + i) % LD_BUF];
    ld->rq_head = (ld->rq_head + (uint32_t)n) % LD_BUF;
    ld->rq_count -= (uint32_t)n;
    if (L(ld, K_ICANON)) {
        uint16_t *len = &ld->lines[ld->lines_head];
        *len = (uint16_t)(*len - n);
        if (*len == 0) {                       /* whole line consumed */
            ld->lines_head = (ld->lines_head + 1) % LD_LINES;
            ld->lines_count--;
        }
    }
    return n;
}

/* ---- canonical editing ---------------------------------------------------------------- */

/* Column at which edit[upto] would be printed: needed to erase a TAB correctly. */
static uint32_t edit_column(const struct ldisc *ld, uint32_t upto) {
    uint32_t col = ld->edit_col;
    for (uint32_t i = 0; i < upto; i++) {
        uint8_t c = ld->edit[i];
        if (c == '\t') col = (col | 7) + 1;
        else if (echoed_as_ctl(ld, c)) col += 2;
        else if (c >= 0x20 && c != 0x7f && (c & 0xc0) != 0x80) col++;
    }
    return col;
}

/* Remove the last character of the edit line and erase it from the screen. */
static void erase_one(struct ldisc *ld, struct obuf *o) {
    if (!ld->edit_len) return;
    uint32_t i = ld->edit_len - 1;
    /* IUTF8: a character is a lead byte plus its continuation bytes. */
    if (I(ld, K_IUTF8))
        while (i > 0 && (ld->edit[i] & 0xc0) == 0x80) i--;
    uint8_t c = ld->edit[i];
    uint32_t cols;
    if (c == '\t') cols = edit_column(ld, ld->edit_len) - edit_column(ld, i);
    else if (echoed_as_ctl(ld, c)) cols = 2;
    else cols = 1;
    ld->edit_len = i;
    if (!L(ld, K_ECHO)) return;
    if (L(ld, K_ECHOE)) {
        for (uint32_t k = 0; k < cols; k++) {
            if (c == '\t') opost_byte(ld, o, '\b');
            else echo_str(ld, o, "\b \b");
        }
    } else {
        echo_byte(ld, o, CC(ld, K_VERASE));
    }
}

static int is_word_char(uint8_t c) { return c != ' ' && c != '\t'; }

static void canon_input(struct ldisc *ld, struct obuf *o, uint8_t c) {
    if (is_cc(ld, c, K_VERASE)) { erase_one(ld, o); return; }
    if (L(ld, K_IEXTEN) && is_cc(ld, c, K_VWERASE)) {
        while (ld->edit_len && !is_word_char(ld->edit[ld->edit_len - 1])) erase_one(ld, o);
        while (ld->edit_len && is_word_char(ld->edit[ld->edit_len - 1])) erase_one(ld, o);
        return;
    }
    if (is_cc(ld, c, K_VKILL)) {
        if (L(ld, K_ECHO) && L(ld, K_ECHOKE) && L(ld, K_ECHOE)) {
            while (ld->edit_len) erase_one(ld, o);
        } else {
            ld->edit_len = 0;
            if (L(ld, K_ECHO)) {
                echo_byte(ld, o, c);
                if (L(ld, K_ECHOK)) opost_byte(ld, o, '\n');
            }
        }
        return;
    }
    if (L(ld, K_IEXTEN) && is_cc(ld, c, K_VREPRINT)) {
        if (L(ld, K_ECHO)) {
            echo_byte(ld, o, c);
            opost_byte(ld, o, '\n');
            ld->edit_col = ld->column;
            for (uint32_t i = 0; i < ld->edit_len; i++) echo_byte(ld, o, ld->edit[i]);
        }
        return;
    }
    if (is_cc(ld, c, K_VEOF)) {   /* completes the line without adding the EOF character */
        commit_line(ld);
        return;
    }
    int eol = c == '\n' || is_cc(ld, c, K_VEOL) || is_cc(ld, c, K_VEOL2);
    /* Keep one byte free so a full line can still be terminated. */
    if (ld->edit_len >= LD_BUF - 1 && !eol) return;
    if (ld->edit_len == 0) ld->edit_col = ld->column;
    ld->edit[ld->edit_len++] = c;
    if (L(ld, K_ECHO) || (c == '\n' && L(ld, K_ECHONL))) echo_byte(ld, o, c);
    if (eol) commit_line(ld);
}

/* ---- input ------------------------------------------------------------------------------ */

static void receive(struct ldisc *ld, struct obuf *o, uint8_t c) {
    if (ld->lnext) {
        ld->lnext = 0;
        if (L(ld, K_ECHO) && L(ld, K_ECHOCTL)) echo_str(ld, o, "\b");  /* remove the '^' */
        goto literal;
    }
    if (I(ld, K_ISTRIP)) c &= 0x7f;
    if (c == '\r') {
        if (I(ld, K_IGNCR)) return;
        if (I(ld, K_ICRNL)) c = '\n';
    } else if (c == '\n' && I(ld, K_INLCR)) {
        c = '\r';
    }
    if (L(ld, K_ISIG)) {
        int sig = is_cc(ld, c, K_VINTR) ? K_SIGINT : is_cc(ld, c, K_VQUIT) ? K_SIGQUIT : 0;
        if (sig || is_cc(ld, c, K_VSUSP)) {
            /* VSUSP is recognised (and swallowed) but no SIGTSTP is sent: there is no job
             * control stop/continue yet. */
            if (!L(ld, K_NOFLSH)) ldisc_flush_input(ld);
            if (L(ld, K_ECHO)) echo_byte(ld, o, c);
            ob_flush(o);
            if (sig && ld->sig) ld->sig(ld->ctx, sig);
            return;
        }
    }
    if (L(ld, K_IEXTEN) && is_cc(ld, c, K_VLNEXT)) {
        ld->lnext = 1;
        if (L(ld, K_ECHO) && L(ld, K_ECHOCTL)) echo_str(ld, o, "^");
        return;
    }
    if (L(ld, K_ICANON)) { canon_input(ld, o, c); return; }
    if (rq_put(ld, c) && L(ld, K_ECHO)) echo_byte(ld, o, c);
    return;
literal:
    if (L(ld, K_ICANON)) {
        if (ld->edit_len >= LD_BUF - 1) return;
        if (ld->edit_len == 0) ld->edit_col = ld->column;
        ld->edit[ld->edit_len++] = c;
        if (L(ld, K_ECHO)) echo_byte(ld, o, c);
    } else if (rq_put(ld, c) && L(ld, K_ECHO)) {
        echo_byte(ld, o, c);
    }
}

void ldisc_receive(struct ldisc *ld, uint8_t c) {
    struct obuf o = { ld, { 0 }, 0 };
    receive(ld, &o, c);
    ob_flush(&o);
}

void ldisc_set_termios(struct ldisc *ld, const struct k_termios *t) {
    int was_canon = L(ld, K_ICANON);
    ld->t = *t;
    int canon = L(ld, K_ICANON);
    if (was_canon && !canon) {
        /* Everything typed so far becomes readable at once: complete lines are already in
         * the read queue; the partial line follows them. */
        for (uint32_t i = 0; i < ld->edit_len; i++) rq_put(ld, ld->edit[i]);
        ld->edit_len = 0;
        ld->lines_head = ld->lines_count = 0;
    } else if (!was_canon && canon) {
        /* Bytes queued in raw mode form one line, so a canonical reader still gets them. */
        ld->lines_head = ld->lines_count = 0;
        if (ld->rq_count) {
            ld->lines[0] = (uint16_t)ld->rq_count;
            ld->lines_count = 1;
        }
    }
}
