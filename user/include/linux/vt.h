/* Virtual console ioctls (Linux's <linux/vt.h>; the subset kern36 implements). Use them on
 * a descriptor of a virtual console (tty1 ... tty4) or of /dev/tty, /dev/console. */
#ifndef _LINUX_VT_H
#define _LINUX_VT_H

#define MIN_NR_CONSOLES 1
#define MAX_NR_CONSOLES 63      /* Linux's limit; kern36 has 4 */

#define VT_OPENQRY    0x5600    /* int *: first console nobody has open, -1 if none */
#define VT_GETSTATE   0x5603    /* struct vt_stat *: active console, bitmap of open ones */
#define VT_ACTIVATE   0x5606    /* switch to console arg (1-based) */
#define VT_WAITACTIVE 0x5607    /* wait until console arg is the active one */

struct vt_stat {
    unsigned short v_active;    /* the active console (1-based) */
    unsigned short v_signal;    /* unused */
    unsigned short v_state;     /* bit N: console N is open (bit 0 always set) */
};
#endif
