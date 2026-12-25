/* The terminals: the virtual consoles tty1..tty4. Glue between the input devices (PS/2 and
 * USB keyboards, serial port), the line discipline (ldisc.c, one per terminal), the output
 * devices (the framebuffer console's virtual screens, the serial port) and the processes
 * reading and writing them.
 *
 *   key press -> IRQ -> keyboard driver decodes -> kbd_input() -> the ACTIVE console's
 *                                                   ldisc_receive() -> echo, signals,
 *   serial byte -> IRQ4 -> ser_input() -> always tty1 ---^      read queue -> wake readers
 *   Alt+F1..F4, Alt+Left/Right -> keyboard driver -> kbd_switch() -> console_vt_switch()
 *   read(0, ...) -> tty_read() sleeps on rwq until the line discipline has a line (or, in
 *   non-canonical mode, VMIN bytes / VTIME expired) -> ldisc_read() -> copy_to_user
 *   write(1, ...) -> tty_write() -> ldisc_write() -> tty_out(): that console's screen
 *                    (drawn only while it is the active one); tty1 also to the serial port
 *
 * Each terminal has its own line discipline (termios, edit buffer, read queue), foreground
 * process group, session and window size. tty1 is /dev/console: init's descriptors, the
 * serial line (input from it goes to tty1, tty1's output is copied to it) and the screen
 * kernel messages are printed on.
 *
 * The line disciplines are shared with interrupt handlers, so every access to them from
 * process context happens with interrupts disabled (irq_save/irq_restore); the wq_sleep
 * pattern of <kernel/sched.h> makes "check, then sleep" atomic with respect to those
 * interrupts. Output (write() and echo) also runs with interrupts disabled, in small chunks,
 * so the console driver is never re-entered and kprintf output interleaves only between
 * chunks. */
#include <kernel/tty.h>
#include <kernel/console.h>
#include <kernel/file.h>
#include <kernel/io.h>
#include <kernel/keyboard.h>
#include <kernel/printk.h>
#include <kernel/proc.h>
#include <kernel/sched.h>
#include <kernel/serial.h>
#include <kernel/string.h>
#include <kernel/timer.h>
#include <kernel/uaccess.h>
#include <kernel/uapi_io.h>
#include <kernel/vt.h>
#include "ldisc.h"

#define TTY_CHUNK 256      /* bytes moved per interrupts-off section */
#define SIGWINCH 28

struct tty {
    struct ldisc ld;
    struct wait_queue rwq;     /* readers waiting for input */
    int index;                 /* 0 = tty1 (the console) ... */
    int pgrp, sid;             /* foreground process group, session (0: not yet set) */
    struct k_winsize ws;
    int ws_set;                /* 0: the size is the screen's */
    int from_serial;           /* the latest input came over the serial line */
    int opens;                 /* open descriptions */
    uint64_t rx_bytes, signals;
};

static struct tty ttys[VT_COUNT];
static int ttys_ready;
/* Input devices: taken while any terminal is open (see tty_attach). */
static int attached;           /* receiving keyboard/serial input */
static int serial_irq;         /* 1: serial input by IRQ4, 0: polled from the timer tick */
static int tick_hooked;
static int total_opens;
static struct wait_queue vt_wq;   /* VT_WAITACTIVE sleepers: woken by every switch */
static uint64_t vt_switches;

struct tty *tty_console(void) { return &ttys[0]; }
int tty_number(const struct tty *t) { return t ? t->index + 1 : 0; }

/* ---- callbacks from the line discipline (interrupts are disabled) --------------------- */

static void tty_out(void *ctx, const char *s, size_t n) {
    struct tty *t = ctx;
    console_vt_write(t->index, s, n);
    if (t->index == 0) serial_write_raw(s, n);   /* the serial line mirrors tty1 */
}

static void tty_signal(void *ctx, int sig) {
    struct tty *t = ctx;
    t->signals++;
    if (t->pgrp > 0) signal_send_pgrp(t->pgrp, sig);
}

/* Process context (the first open: init's console). Allocates the screens of tty2..tty4. */
static void tty_init_once(void) {
    if (ttys_ready) return;
    for (int i = 0; i < VT_COUNT; i++) {
        ttys[i].index = i;
        ldisc_init(&ttys[i].ld, tty_out, tty_signal, &ttys[i]);
        if (console_vt_alloc(i) < 0) kprintf("tty: no memory for the screen of tty%d\n", i + 1);
    }
    ttys_ready = 1;
}

/* ---- input (interrupt context, or the timer-tick poll) ---------------------------------- */

static void input_done(struct tty *t) {
    wq_wake_all(&t->rwq);
    io_poll_wake();
}

/* Keys go to the terminal on the screen. One nobody has open (no login there) drops them. */
static void kbd_input(const char *s, unsigned n) {
    struct tty *t = &ttys[console_vt_active()];
    if (!t->opens) return;
    t->from_serial = 0;
    for (unsigned i = 0; i < n; i++) {
        uint8_t c = (uint8_t)s[i];
        /* The keyboard driver reports Backspace as '\b' and Enter as '\n' (what the kernel
         * shell wants). A terminal sends DEL (the default VERASE) and CR, as the Linux
         * console does; ICRNL turns the CR into NL in cooked mode, and raw-mode programs
         * (editors) see the CR they expect. */
        if (c == '\b') c = 0x7f;
        else if (c == '\n') c = '\r';
        ldisc_receive(&t->ld, c);
        t->rx_bytes++;
    }
    input_done(t);
}

static void ser_input(char c) {
    struct tty *t = &ttys[0];
    if (!t->opens) return;
    t->from_serial = 1;
    ldisc_receive(&t->ld, (uint8_t)c);
    t->rx_bytes++;
    input_done(t);
}

/* A console switch key (interrupts disabled). */
static void kbd_switch(int action) {
    int cur = console_vt_active();
    int to = vt_action_target(action, cur, VT_COUNT);
    if (to < 0 || to == cur || console_vt_switch(to) < 0) return;
    vt_switches++;
    wq_wake_all(&vt_wq);
}

/* VT_ACTIVATE (process context): switch to console idx (0-based). */
static int vt_activate(int idx) {
    uint64_t fl = irq_save();
    int r = 0;
    if (idx != console_vt_active()) {
        r = console_vt_switch(idx);
        if (r == 0) { vt_switches++; wq_wake_all(&vt_wq); }
    }
    irq_restore(fl);
    return r < 0 ? -VFS_ENXIO : 0;
}

/* Fallback when an input IRQ is not available: poll from the 1 kHz timer tick. */
static void tty_tick(void) {
    if (!attached) return;
    if (!keyboard_using_irq()) keyboard_poll();
    if (!serial_irq) serial_poll_rx();
}

/* The terminals take the keyboards and the serial port while any of them is open, and give
 * them back to the kernel shell when the last description of the last one is closed. */
static void tty_attach(void) {
    if (attached) return;
    attached = 1;
    keyboard_set_input_hook(kbd_input);
    keyboard_set_switch_hook(kbd_switch);
    serial_irq = serial_set_rx_hook(ser_input);
    if (!tick_hooked && sched_tick_hook_register(tty_tick) == 0) tick_hooked = 1;
}

static void tty_detach(void) {
    if (!attached) return;
    attached = 0;
    keyboard_set_input_hook(0);
    keyboard_set_switch_hook(0);
    serial_set_rx_hook(0);
}

void tty_detach_input(void) { tty_detach(); }

/* Statistics of tty1 (the console: the tests' terminal), and the input attachment. */
void tty_get_stats(struct tty_stats *out) {
    out->rx_bytes = ttys[0].rx_bytes;
    out->signals = ttys[0].signals;
    out->rx_dropped = 0;
    out->attached = attached;
    out->opens = ttys[0].opens;
}

/* The first process to use the terminal becomes its session and foreground group, unless
 * TIOCSCTTY / TIOCSPGRP said otherwise (init normally does this implicitly). */
static void claim_if_unowned(struct tty *t) {
    struct proc *p = proc_current();
    if (t->sid || !p) return;
    t->sid = proc_sid(p);
    t->pgrp = proc_pgid(p);
}

/* ---- file operations ------------------------------------------------------------------- */

/* Sleep until woken (or timeout_ms, if nonzero). Called and returns with interrupts off. */
static int tty_wait(struct tty *t, uint64_t timeout_ms) {
    if (timeout_ms) return wq_sleep_timeout(&t->rwq, 1, timeout_ms);
    return wq_sleep(&t->rwq, 1);
}

static int64_t tty_read(struct file *f, struct io_buf *b, uint64_t *off) {
    (void)off;
    struct tty *t = f->priv;
    claim_if_unowned(t);
    uint8_t kbuf[TTY_CHUNK];
    size_t want = iobuf_left(b) < sizeof kbuf ? iobuf_left(b) : sizeof kbuf;
    int nonblock = (f->flags & K_O_NONBLOCK) != 0;
    int eof = 0, r = 0;
    size_t n = 0;
    uint64_t fl = irq_save();
    if (t->ld.t.c_lflag & K_ICANON) {
        while (!ldisc_readable(&t->ld)) {
            if (nonblock) { r = -VFS_EAGAIN; goto out; }
            if ((r = tty_wait(t, 0)) < 0) goto out;
        }
    } else {
        /* POSIX 11.1.7, non-canonical mode input processing. */
        unsigned vmin = t->ld.t.c_cc[K_VMIN], vtime = t->ld.t.c_cc[K_VTIME];
        uint64_t tmo = (uint64_t)vtime * 100;   /* VTIME is in tenths of a second */
        size_t target = vmin < want ? vmin : want;
        if (vmin == 0 && vtime == 0) {
            /* pure poll: return whatever is there, possibly nothing */
        } else if (vmin == 0) {
            /* read timer: wait at most VTIME for the first byte */
            uint64_t deadline = timer_ns() + tmo * 1000000ull;
            while (!ldisc_queued(&t->ld)) {
                if (nonblock) { r = -VFS_EAGAIN; goto out; }
                uint64_t now = timer_ns();
                if (now >= deadline) break;
                uint64_t left = (deadline - now) / 1000000ull;
                r = tty_wait(t, left ? left : 1);
                if (r == -K_ETIMEDOUT) { r = 0; break; }
                if (r < 0) goto out;
            }
        } else {
            /* wait for the first byte without a timeout, then until VMIN bytes are there or
             * (VTIME > 0) no byte arrived for VTIME: the inter-byte timer */
            while (ldisc_queued(&t->ld) < target) {
                if (nonblock) {
                    if (ldisc_queued(&t->ld)) break;
                    r = -VFS_EAGAIN;
                    goto out;
                }
                uint32_t before = ldisc_queued(&t->ld);
                r = tty_wait(t, before && vtime ? tmo : 0);
                if (r == -K_ETIMEDOUT) {
                    r = 0;
                    if (ldisc_queued(&t->ld) == before) break;
                    continue;
                }
                if (r < 0) {
                    if (ldisc_queued(&t->ld)) r = 0; /* return what we have */
                    else goto out;
                    break;
                }
            }
        }
    }
    n = ldisc_read(&t->ld, kbuf, want, &eof);
out:
    irq_restore(fl);
    if (r < 0) return r;
    if (n && iobuf_put(b, kbuf, n) < 0) return -VFS_EFAULT; /* the input is lost, as on Linux */
    return (int64_t)n;
}

static int64_t tty_write(struct file *f, struct io_buf *b, uint64_t *off) {
    (void)off;
    struct tty *t = f->priv;
    claim_if_unowned(t);
    uint8_t kbuf[TTY_CHUNK];
    int64_t total = 0;
    while (iobuf_left(b)) {
        size_t n = iobuf_left(b) < sizeof kbuf ? iobuf_left(b) : sizeof kbuf;
        if (iobuf_get(b, kbuf, n) < 0) return total ? total : -VFS_EFAULT;
        uint64_t fl = irq_save();
        ldisc_write(&t->ld, kbuf, n);
        irq_restore(fl);
        total += (int64_t)n;
    }
    return total;
}

static int put_int(unsigned long arg, int v) {
    return copy_to_user((void *)arg, &v, sizeof v) < 0 ? -VFS_EFAULT : 0;
}
static int get_int(unsigned long arg, int *v) {
    return copy_from_user(v, (const void *)arg, sizeof *v) < 0 ? -VFS_EFAULT : 0;
}

static int tty_ioctl(struct file *f, unsigned long cmd, unsigned long arg) {
    struct tty *t = f->priv;
    claim_if_unowned(t);
    struct k_termios tio;
    struct k_winsize ws;
    int v, r;
    uint64_t fl;
    switch (cmd) {
    case K_TCGETS:
        fl = irq_save();
        tio = t->ld.t;
        irq_restore(fl);
        return copy_to_user((void *)arg, &tio, sizeof tio) < 0 ? -VFS_EFAULT : 0;
    case K_TCSETS: case K_TCSETSW: case K_TCSETSF:
        /* Output is never queued (it is written synchronously), so "wait for output to
         * drain" (TCSETSW) needs no waiting. */
        if (copy_from_user(&tio, (const void *)arg, sizeof tio) < 0) return -VFS_EFAULT;
        fl = irq_save();
        if (cmd == K_TCSETSF) ldisc_flush_input(&t->ld);
        ldisc_set_termios(&t->ld, &tio);
        irq_restore(fl);
        wq_wake_all(&t->rwq);   /* readers re-check: the mode may have made data readable */
        io_poll_wake();
        return 0;
    case K_TIOCGWINSZ:
        if (!t->ws_set) {
            int cols, rows;
            console_get_size(&cols, &rows);
            memset(&ws, 0, sizeof ws);
            ws.ws_col = (uint16_t)(cols ? cols : 80);
            ws.ws_row = (uint16_t)(rows ? rows : 25);
        } else {
            ws = t->ws;
        }
        return copy_to_user((void *)arg, &ws, sizeof ws) < 0 ? -VFS_EFAULT : 0;
    case K_TIOCSWINSZ:
        if (copy_from_user(&ws, (const void *)arg, sizeof ws) < 0) return -VFS_EFAULT;
        r = !t->ws_set || memcmp(&ws, &t->ws, sizeof ws);
        t->ws = ws;
        t->ws_set = ws.ws_row || ws.ws_col;   /* 0 by 0: back to the screen's own size */
        if (r && t->pgrp > 0) signal_send_pgrp(t->pgrp, SIGWINCH);
        return 0;
    case K_TIOCK36SERIAL:
        return put_int(arg, t->from_serial);
    case K_TIOCGPGRP:
        return put_int(arg, t->pgrp);
    case K_TIOCSPGRP:
        if ((r = get_int(arg, &v)) < 0) return r;
        if (v <= 0) return -VFS_EINVAL;
        t->pgrp = v;   /* no check that the group exists in the session (no job control) */
        return 0;
    case K_TIOCGSID:
        if (!t->sid) return -VFS_ENOTTY;
        return put_int(arg, t->sid);
    case K_TIOCSCTTY: {
        struct proc *p = proc_current();
        if (p) { t->sid = proc_sid(p); t->pgrp = proc_pgid(p); }
        io_ctx_current()->ctty = t;
        return 0;
    }
    case K_TIOCNOTTY:
        if (io_ctx_current()->ctty != t) return -VFS_ENOTTY;
        io_ctx_current()->ctty = 0;
        return 0;
    case K_FIONREAD:
        fl = irq_save();
        v = (int)ldisc_queued(&t->ld);
        irq_restore(fl);
        return put_int(arg, v);
    case K_TCFLSH:
        if (arg > 2) return -VFS_EINVAL;
        if (arg != K_TCOFLUSH) {
            fl = irq_save();
            ldisc_flush_input(&t->ld);
            irq_restore(fl);
        }
        return 0;
    case K_TCSBRK: case K_TCXONC:
        return 0;           /* tcdrain / tcflow: output is synchronous, nothing to do */
    case K_TIOCOUTQ:
        return put_int(arg, 0);
    /* Virtual consoles (Linux's ioctls, linux/vt.h). Any process may switch consoles from a
     * terminal it has open (chvt(1)); Linux asks for the console's owner or
     * CAP_SYS_TTY_CONFIG. Consoles are numbered from 1, like their names. */
    case K_VT_GETSTATE: {
        struct k_vt_stat vs;
        memset(&vs, 0, sizeof vs);
        vs.v_active = (uint16_t)(console_vt_active() + 1);
        vs.v_state = 1;                       /* bit 0 is always set, as on Linux */
        for (int i = 0; i < VT_COUNT; i++)
            if (ttys[i].opens) vs.v_state |= (uint16_t)(1u << (i + 1));
        return copy_to_user((void *)arg, &vs, sizeof vs) < 0 ? -VFS_EFAULT : 0;
    }
    case K_VT_OPENQRY:
        v = -1;
        for (int i = 0; i < VT_COUNT && v < 0; i++) if (!ttys[i].opens) v = i + 1;
        return put_int(arg, v);
    case K_VT_ACTIVATE:
        if (arg < 1 || arg > VT_COUNT) return -VFS_ENXIO;
        return vt_activate((int)arg - 1);
    case K_VT_WAITACTIVE:
        if (arg < 1 || arg > VT_COUNT) return -VFS_ENXIO;
        fl = irq_save();
        r = 0;
        while (console_vt_active() != (int)arg - 1)
            if ((r = wq_sleep(&vt_wq, 1)) < 0) break;
        irq_restore(fl);
        return r < 0 ? r : 0;
    }
    return -VFS_ENOTTY;
}

static int tty_poll(struct file *f) {
    struct tty *t = f->priv;
    uint64_t fl = irq_save();
    int ev = K_POLLOUT | K_POLLWRNORM;
    if (ldisc_readable(&t->ld)) ev |= K_POLLIN | K_POLLRDNORM;
    irq_restore(fl);
    return ev;
}

static int tty_stat(struct file *f, struct vfs_stat *st) {
    struct tty *t = f->priv;
    memset(st, 0, sizeof *st);
    st->mode = VFS_S_IFCHR | 0620;
    st->rdev = f->rdev ? f->rdev : DEV_MKDEV(4, (uint32_t)t->index + 1);
    st->ino = 2 + (uint64_t)t->index;
    st->nlink = 1;
    st->blksize = 1024;
    st->dev = 0xff;   /* devfs-like, not a mounted filesystem's index */
    return 0;
}

static void tty_release(struct file *f) {
    struct tty *t = f->priv;
    if (--t->opens == 0) {
        /* Nobody has this terminal open any more (its login session ended): forget the
         * session and anything typed, and go back to the default settings, so the next
         * login there starts clean even if a program left it in raw mode. */
        struct k_termios def;
        ldisc_default_termios(&def);
        uint64_t fl = irq_save();
        t->sid = t->pgrp = 0;
        t->ws_set = 0;
        ldisc_flush_input(&t->ld);
        ldisc_set_termios(&t->ld, &def);
        irq_restore(fl);
    }
    if (--total_opens == 0) tty_detach();
}

static const struct file_ops tty_fops = {
    .name = "tty",
    .read = tty_read,
    .write = tty_write,
    .ioctl = tty_ioctl,
    .poll = tty_poll,
    .stat = tty_stat,
    .release = tty_release,
};

static int open_tty(struct file *f, struct tty *t) {
    f->ops = &tty_fops;
    f->priv = t;
    t->opens++;
    if (total_opens++ == 0) tty_attach();
    return 0;
}

int tty_open_console(struct file *f) {
    tty_init_once();
    if (!f->rdev) f->rdev = DEV_MKDEV(5, 1);
    return open_tty(f, &ttys[0]);
}

int tty_open_vt(struct file *f, int n) {
    if (n < 1 || n > VT_COUNT) return -VFS_ENXIO;
    tty_init_once();
    return open_tty(f, &ttys[n - 1]);
}

/* /dev/tty: the caller's controlling terminal (ENXIO without one, as on Linux). */
int tty_open_ctty(struct file *f) {
    tty_init_once();
    struct tty *t = io_ctx_current()->ctty;
    if (!t) return -VFS_ENXIO;
    return open_tty(f, t);
}

int tty_vt_active(void) { return console_vt_active() + 1; }
