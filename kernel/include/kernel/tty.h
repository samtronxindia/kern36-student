/* Terminals. Implemented by I/O (kernel/tty/). The terminals are the virtual consoles
 * tty1..tty4 (VT_COUNT, <kernel/vt.h>): input from the keyboards (PS/2, USB) goes to the
 * one on the screen, output to its own screen of the framebuffer console; tty1 is also
 * the console (/dev/console, init's terminal) and is the one connected to the serial port.
 * Each has its own line discipline (kernel/tty/ldisc.c). docs/io.md section 6. */
#ifndef KERNEL_TTY_H
#define KERNEL_TTY_H
#include <stdint.h>

struct tty;
struct file;
struct tty *tty_console(void);
/* Make f a description of the console terminal (sets ops/priv). The first open attaches
 * the terminal to the keyboard and serial input; the last close detaches it, so the kernel
 * shell gets the raw devices back. */
int tty_open_console(struct file *f);
/* Make f a description of virtual console n (1..VT_COUNT; /dev/ttyN). */
int tty_open_vt(struct file *f, int n);
/* Make f a description of the caller's controlling terminal (/dev/tty); -ENXIO if none. */
int tty_open_ctty(struct file *f);
/* 1..VT_COUNT for a terminal (tty1 ...), 0 for NULL. */
int tty_number(const struct tty *t);
/* The console on the screen, 1..VT_COUNT. */
int tty_vt_active(void);
/* Console terminal statistics for tests: characters received and signals generated. */
struct tty_stats { uint64_t rx_bytes, signals, rx_dropped; int attached, opens; };
void tty_get_stats(struct tty_stats *out);
/* The number of the controlling terminal of the process whose I/O state this is (1 for
 * tty1 = the console, 2 for tty2 ...), 0 if it has none (for k36_procinfo.tty; the process
 * core calls it with the process's I/O state). */
int io_proc_tty(void *io_state);
/* Give the keyboard and serial port back to the kernel shell (fallback when no init runs). */
void tty_detach_input(void);
#endif
