/* PS/2 keyboard behind an i8042-compatible controller.
 *
 * On the Acer Nitro 5 there is no discrete 8042: the embedded controller (EC) emulates it
 * on ports 0x60/0x64 and presents the internal keyboard as port-1 device. EC emulations
 * are known to answer some controller commands late or not at all (self-test, interface
 * test, scan-code-set selection), so every step here is bounded and a timeout is logged and
 * tolerated rather than treated as fatal. Only "status port reads 0xFF" (nothing decodes
 * the port) is taken as "no controller".
 *
 * Scan codes: the controller's translation (config byte bit 6) is left ON, so the keyboard
 * runs in set 2 and we decode set 1, which every keyboard/EC supports.
 *
 * Input path: IRQ1 -> kbd_irq() -> decode -> lock-free single-producer/single-consumer ring
 * -> keyboard_getchar(). If irq_register_isa() fails (kernel core not ready), or IRQ1 turns
 * out never to arrive, the consumer polls the controller itself.
 *
 * References: IBM PS/2 Hardware Interface Technical Reference (8042 commands),
 * ACPI 6.5 5.2.9.3 (IA-PC boot architecture flags), OSDev "8042 PS/2 Controller".
 */
#include <kernel/keyboard.h>
#include <kernel/acpi.h>
#include <kernel/io.h>
#include <kernel/irq.h>
#include <kernel/printk.h>
#include <kernel/timer.h>
#include <kernel/vt.h>
#include <stdint.h>

/* timer_ticks() has no weak stub in kernel/stubs.c; reference it weakly so we can tell
 * whether a periodic tick exists (needed before relying on hlt to wake us up). */
extern uint64_t timer_ticks(void) __attribute__((weak));

#define DATA   0x60
#define STATUS 0x64 /* read */
#define CMD    0x64 /* write */
#define ST_OUT_FULL 0x01
#define ST_IN_FULL  0x02
#define ST_AUX_DATA 0x20 /* byte in the output buffer came from port 2 (mouse) */

#define CFG_PORT1_IRQ   0x01
#define CFG_PORT2_IRQ   0x02
#define CFG_PORT1_CLKOFF 0x10
#define CFG_TRANSLATE   0x40

/* Each iteration costs ~1-2 us (io_wait plus a status read through LPC/eSPI to the EC). */
#define SPIN_SHORT 50000   /* ~50-100 ms: controller command / response */
#define SPIN_RESET 500000  /* ~0.5-1 s: keyboard reset + basic assurance test */

/* ---- ring buffer (producer: IRQ handler or poll; consumer: keyboard_getchar) ---- */
#define KBUF_SIZE 256
static volatile uint8_t kbuf[KBUF_SIZE];
static volatile uint32_t khead, ktail;

/* The terminal's input hook (see keyboard.h); NULL: keys go to the ring buffer. */
static void (*input_hook)(const char *s, unsigned n);

static void kbuf_push_str(const char *s, uint32_t n) {
    if (input_hook) { input_hook(s, n); return; }
    if (KBUF_SIZE - (khead - ktail) < n) return; /* full: drop the whole key */
    uint32_t h = khead;
    for (uint32_t i = 0; i < n; i++) kbuf[(h + i) % KBUF_SIZE] = (uint8_t)s[i];
    __asm__ volatile("" ::: "memory"); /* data before index (single CPU: compiler barrier) */
    khead = h + n;
}
static void kbuf_push(char c) { kbuf_push_str(&c, 1); }

/* Virtual console switch keys (see keyboard.h): the terminal layer's hook, if any. */
static void (*switch_hook)(int action);
void keyboard_set_switch_hook(void (*fn)(int action)) {
    uint64_t f = irq_save();
    switch_hook = fn;
    irq_restore(f);
}
void keyboard_switch(int action) {
    uint64_t f = irq_save();
    if (switch_hook) switch_hook(action);
    irq_restore(f);
}

/* Addition (usb): decoded bytes from other keyboards (USB HID, kernel/drivers/usb/hid.c)
 * take exactly the same path as PS/2 keys: the terminal's hook, else the ring buffer. */
void keyboard_inject(const char *s, unsigned n) {
    uint64_t f = irq_save();
    kbuf_push_str(s, n);
    irq_restore(f);
}
/* USB keyboards without the scheduler's tick (kernel shell fallback): poll them here. */
extern void usb_poll(void) __attribute__((weak));

/* ---- controller access ---- */
static int ctrl_present;
static int irq_mode;
static int stale_wakeups;
static uint32_t stale_spins;

static int wait_in_empty(void) {
    for (int i = 0; i < SPIN_SHORT; i++) {
        if (!(inb(STATUS) & ST_IN_FULL)) return 0;
        io_wait();
    }
    return -1;
}

static int wait_out_full(int spins) {
    for (int i = 0; i < spins; i++) {
        if (inb(STATUS) & ST_OUT_FULL) return 0;
        io_wait();
    }
    return -1;
}

static int ctrl_cmd(uint8_t c) {
    if (wait_in_empty()) return -1;
    outb(CMD, c);
    return 0;
}

static int ctrl_write_data(uint8_t v) {
    if (wait_in_empty()) return -1;
    outb(DATA, v);
    return 0;
}

static int ctrl_read(int spins) {
    if (wait_out_full(spins)) return -1;
    return inb(DATA);
}

static void flush_output(void) {
    for (int i = 0; i < 32 && (inb(STATUS) & ST_OUT_FULL); i++) {
        (void)inb(DATA);
        io_wait();
    }
}

/* Send a byte to the keyboard and wait for ACK (0xFA), retrying on RESEND (0xFE). */
static int kbd_send(uint8_t b) {
    for (int tries = 0; tries < 3; tries++) {
        if (ctrl_write_data(b)) return -1;
        int r = ctrl_read(SPIN_SHORT);
        if (r == 0xFA) return 0;
        if (r != 0xFE) return r < 0 ? -1 : -2; /* timeout / unexpected */
    }
    return -2;
}

/* ---- scan code set 1 decoding (US layout) ---- */
static const char map_lo[] =
    "\0\x1b" "1234567890-=" "\b\t" "qwertyuiop[]" "\n\0" "asdfghjkl;'`" "\0\\" "zxcvbnm,./" "\0*\0 ";
static const char map_hi[] =
    "\0\x1b" "!@#$%^&*()_+" "\b\t" "QWERTYUIOP{}" "\n\0" "ASDFGHJKL:\"~" "\0|" "ZXCVBNM<>?" "\0*\0 ";
_Static_assert(sizeof map_lo - 1 == 0x3A && sizeof map_hi - 1 == 0x3A, "scancode map size");
/* Keypad 0x47..0x53 with Num Lock on. */
static const char keypad_num[] = "789-456+1230.";

static struct {
    uint8_t lshift, rshift, lctrl, rctrl, lalt, ralt, lgui, rgui;
    uint8_t caps, num, scroll;
    uint8_t caps_held, num_held, scroll_held;
    uint8_t e0, e1_skip;
    uint8_t led_state; /* 0 idle, 1 sent 0xED awaiting ACK, 2 sent mask awaiting ACK */
} ks;

static void leds_update(void) {
    if (ks.led_state) return; /* one LED update in flight at a time */
    /* Called with the controller idle in IRQ/poll context; a short bounded wait is fine. */
    if (ctrl_write_data(0xED) == 0) ks.led_state = 1;
}

static void push_nav(uint8_t code) {
    switch (code) {
    case 0x48: kbuf_push_str("\x1b[A", 3); break;  /* up */
    case 0x50: kbuf_push_str("\x1b[B", 3); break;  /* down */
    case 0x4D: kbuf_push_str("\x1b[C", 3); break;  /* right */
    case 0x4B: kbuf_push_str("\x1b[D", 3); break;  /* left */
    case 0x47: kbuf_push_str("\x1b[H", 3); break;  /* home */
    case 0x4F: kbuf_push_str("\x1b[F", 3); break;  /* end */
    case 0x52: kbuf_push_str("\x1b[2~", 4); break; /* insert */
    case 0x53: kbuf_push_str("\x1b[3~", 4); break; /* delete */
    case 0x49: kbuf_push_str("\x1b[5~", 4); break; /* page up */
    case 0x51: kbuf_push_str("\x1b[6~", 4); break; /* page down */
    default: break;
    }
}

static unsigned vt_mods(void) {
    return (ks.lshift || ks.rshift ? VTMOD_SHIFT : 0) | (ks.lctrl || ks.rctrl ? VTMOD_CTRL : 0) |
           (ks.lalt || ks.ralt ? VTMOD_ALT : 0) | (ks.lgui || ks.rgui ? VTMOD_GUI : 0);
}

/* A console switch key (Alt+F1.., Alt+Left/Right)? Then switch and swallow the key. The
 * modifiers stay tracked as usual, so releasing Alt afterwards is seen (no stuck Alt). */
static int vt_switch_key(int key) {
    int a = vt_key_action(key, vt_mods());
    if (!a) return 0;
    keyboard_switch(a);
    return 1;
}

/* Set 1 make codes of F1..F10 (0x3B..0x44), F11 (0x57), F12 (0x58) -> 1..12; 0 otherwise. */
static int fkey_number(uint8_t code) {
    if (code >= 0x3B && code <= 0x44) return code - 0x3B + 1;
    if (code == 0x57) return 11;
    if (code == 0x58) return 12;
    return 0;
}

static void process_byte(uint8_t b) {
    if (ks.led_state && (b == 0xFA || b == 0xFE)) {
        if (b == 0xFA && ks.led_state == 1) {
            uint8_t mask = (uint8_t)((ks.scroll ? 1 : 0) | (ks.num ? 2 : 0) | (ks.caps ? 4 : 0));
            ks.led_state = ctrl_write_data(mask) == 0 ? 2 : 0;
        } else {
            ks.led_state = 0; /* final ACK, or RESEND: give up on this update */
        }
        return;
    }
    /* A scancode where an ACK was expected: the keyboard/EC ignored the LED command
     * (some EC emulations do). Drop the update instead of waiting forever. */
    if (ks.led_state) ks.led_state = 0;
    if (b == 0x00 || b == 0xFF || b == 0xFA || b == 0xFE || b == 0xEE)
        return; /* buffer overrun / error / stray ACK / echo */
    if (ks.e1_skip) { ks.e1_skip--; return; }
    if (b == 0xE1) { ks.e1_skip = 5; return; } /* Pause: E1 1D 45 E1 9D C5, no release */
    if (b == 0xE0) { ks.e0 = 1; return; }

    int release = b & 0x80;
    uint8_t code = b & 0x7F;
    int ext = ks.e0;
    ks.e0 = 0;

    if (ext) {
        switch (code) {
        case 0x2A: case 0x36: return;                 /* fake shifts around PrtSc etc. */
        case 0x1D: ks.rctrl = !release; return;
        case 0x38: ks.ralt = !release; return;        /* AltGr */
        case 0x5B: ks.lgui = !release; return;        /* left Windows / Command */
        case 0x5C: ks.rgui = !release; return;
        default: break;
        }
        if (release) return;
        if ((code == 0x4B && vt_switch_key(VTKEY_LEFT)) || (code == 0x4D && vt_switch_key(VTKEY_RIGHT)))
            return;
        if (code == 0x1C) kbuf_push('\n');            /* keypad Enter */
        else if (code == 0x35) kbuf_push('/');        /* keypad / */
        else push_nav(code);                          /* arrows, Home, Del, ...; others dropped */
        return;
    }

    switch (code) {
    case 0x2A: ks.lshift = !release; return;
    case 0x36: ks.rshift = !release; return;
    case 0x1D: ks.lctrl = !release; return;
    case 0x38: ks.lalt = !release; return;
    case 0x3A:
        if (!release && !ks.caps_held) { ks.caps ^= 1; leds_update(); }
        ks.caps_held = !release;
        return;
    case 0x45:
        if (!release && !ks.num_held) { ks.num ^= 1; leds_update(); }
        ks.num_held = !release;
        return;
    case 0x46:
        if (!release && !ks.scroll_held) { ks.scroll ^= 1; leds_update(); }
        ks.scroll_held = !release;
        return;
    default: break;
    }
    if (release) return;

    int shift = ks.lshift || ks.rshift;
    int ctrl = ks.lctrl || ks.rctrl;

    int fk = fkey_number(code);
    if (fk) { vt_switch_key(fk); return; }            /* other F-keys produce nothing */
    if (code >= 0x47 && code <= 0x53 && code != 0x4A && code != 0x4E) {
        if (ks.num && !shift) kbuf_push(keypad_num[code - 0x47]);
        else if ((code == 0x4B && vt_switch_key(VTKEY_LEFT)) || (code == 0x4D && vt_switch_key(VTKEY_RIGHT)))
            return;                                   /* keypad 4/6 as arrows */
        else if (code != 0x4C) push_nav(code);      /* keypad 5 has no navigation meaning */
        return;
    }
    if (code == 0x4A) { kbuf_push('-'); return; }
    if (code == 0x4E) { kbuf_push('+'); return; }

    char c = 0;
    if (code < 0x3A) c = shift ? map_hi[code] : map_lo[code];
    else if (code == 0x56) c = shift ? '|' : '\\'; /* ISO 102nd key */
    if (!c) return; /* F-keys, unknown */

    if (ks.caps && ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')))
        c ^= 0x20; /* Caps Lock inverts the case chosen by Shift, letters only */
    if (ctrl) {
        if ((c >= 'a' && c <= 'z') || (c >= '@' && c <= '_')) c &= 0x1F;
        else if (c == '?') c = 0x7F;
        else return;
    }
    kbuf_push(c);
}

/* Drain whatever the controller holds. Caller has interrupts disabled. */
static void poll_controller(void) {
    for (int i = 0; i < 16; i++) {
        uint8_t st = inb(STATUS);
        if (!(st & ST_OUT_FULL)) break;
        uint8_t b = inb(DATA);
        if (st & ST_AUX_DATA) continue; /* mouse byte; port 2 is not used yet */
        process_byte(b);
    }
}

static void kbd_irq(struct interrupt_frame *f, void *ctx) {
    (void)f; (void)ctx;
    uint8_t st = inb(STATUS);
    if (!(st & ST_OUT_FULL)) return; /* spurious / already drained */
    uint8_t b = inb(DATA);
    if (st & ST_AUX_DATA) return;
    stale_wakeups = 0;
    process_byte(b);
}

static void check_fadt(void) {
    const struct acpi_sdt_header *fadt = acpi_find_table("FACP", 0);
    if (!fadt) {
        kprintf("ps2kbd: no FADT available, probing i8042 anyway\n");
        return;
    }
    /* IAPC_BOOT_ARCH is a 16-bit field at byte offset 109 (ACPI 2.0+, FADT revision >= 3).
     * Bit 1 = "8042 present". Firmware on laptops with an EC-emulated 8042 is notorious for
     * leaving it clear, so this is only logged; the probe below decides. */
    if (fadt->revision >= 3 && fadt->length >= 111) {
        const uint8_t *p = (const uint8_t *)fadt;
        uint16_t arch = (uint16_t)(p[109] | (p[110] << 8));
        kprintf("ps2kbd: FADT IAPC_BOOT_ARCH=0x%x (8042 %s, legacy devices %s)\n", arch,
                (arch & 2) ? "present" : "NOT flagged", (arch & 1) ? "yes" : "no");
    } else {
        kprintf("ps2kbd: FADT rev %u has no IAPC_BOOT_ARCH, probing anyway\n", fadt->revision);
    }
}

int keyboard_init(void) {
    check_fadt();
    if (inb(STATUS) == 0xFF) {
        kprintf("ps2kbd: no i8042 controller (status port reads 0xff)\n");
        return -1;
    }
    uint64_t fl = irq_save();

    /* 1. Disable both ports so no device traffic interferes, then drain stale bytes. */
    if (ctrl_cmd(0xAD) || ctrl_cmd(0xA7)) kprintf("ps2kbd: timeout disabling ports\n");
    flush_output();

    /* 2. Configuration byte: interrupts off while we set things up, translation on. */
    int cfg = -1;
    if (ctrl_cmd(0x20) == 0) cfg = ctrl_read(SPIN_SHORT);
    if (cfg < 0) {
        kprintf("ps2kbd: could not read config byte, assuming defaults\n");
        cfg = CFG_TRANSLATE;
    }
    uint8_t c8 = (uint8_t)cfg;
    c8 &= (uint8_t)~(CFG_PORT1_IRQ | CFG_PORT2_IRQ);
    c8 |= CFG_TRANSLATE;
    if (ctrl_cmd(0x60) || ctrl_write_data(c8)) kprintf("ps2kbd: timeout writing config byte\n");

    /* 3. Controller self-test. Some EC emulations never answer or reset the config byte
     * as a side effect: tolerate a timeout, and rewrite the config afterwards. */
    int r = ctrl_cmd(0xAA) == 0 ? ctrl_read(SPIN_SHORT) : -1;
    if (r != 0x55) kprintf("ps2kbd: controller self-test %s (%x), continuing\n",
                           r < 0 ? "timed out" : "failed", r < 0 ? 0 : r);
    if (ctrl_cmd(0x60) || ctrl_write_data(c8)) kprintf("ps2kbd: timeout rewriting config byte\n");

    /* 4. Port 1 interface test (0 = OK). Informational only. */
    r = ctrl_cmd(0xAB) == 0 ? ctrl_read(SPIN_SHORT) : -1;
    if (r != 0x00) kprintf("ps2kbd: port 1 interface test result %x, continuing\n", r < 0 ? 0xFFFF : r);

    /* 5. Enable port 1 and reset the keyboard: expect ACK then 0xAA (BAT passed). */
    if (ctrl_cmd(0xAE)) kprintf("ps2kbd: timeout enabling port 1\n");
    flush_output();
    r = kbd_send(0xFF);
    if (r == 0) {
        int bat = ctrl_read(SPIN_RESET);
        if (bat != 0xAA) kprintf("ps2kbd: keyboard reset: BAT result %x, continuing\n", bat < 0 ? 0xFFFF : bat);
    } else {
        kprintf("ps2kbd: keyboard reset not acknowledged (%d), continuing\n", r);
    }
    flush_output();

    /* 6. Ask for scan code set 2 (translated to set 1 by the controller). Most keyboards
     * default to it; some ECs reject F0, which is harmless. */
    if (kbd_send(0xF0) == 0 && kbd_send(0x02) == 0) { /* ok */ }
    else kprintf("ps2kbd: set-2 selection not acknowledged, using keyboard default\n");
    if (kbd_send(0xF4)) kprintf("ps2kbd: enable-scanning not acknowledged\n");
    flush_output();

    /* 7. Interrupts. irq_register_isa returns <0 until the kernel core implements it. */
    int vec = irq_register_isa(1, kbd_irq, 0);
    if (vec >= 0) {
        c8 |= CFG_PORT1_IRQ;
        irq_mode = 1;
    }
    c8 &= (uint8_t)~CFG_PORT1_CLKOFF;
    if (ctrl_cmd(0x60) || ctrl_write_data(c8)) kprintf("ps2kbd: timeout writing final config\n");
    flush_output();
    ctrl_present = 1;
    irq_restore(fl);

    if (irq_mode) kprintf("ps2kbd: i8042 ready, config 0x%02x, IRQ1 -> vector 0x%x\n", c8, (unsigned)vec);
    else kprintf("ps2kbd: i8042 ready, config 0x%02x, IRQ1 unavailable: polling mode\n", c8);
    return 0;
}

static int interrupts_enabled(void) {
    uint64_t f;
    __asm__ volatile("pushfq; pop %0" : "=r"(f));
    return (f >> 9) & 1;
}

int keyboard_getchar(void) {
    if (usb_poll) usb_poll();
    /* Poll when IRQ1 is not in use, or when interrupts are off and it could not arrive. */
    if (ctrl_present && (!irq_mode || !interrupts_enabled())) {
        uint64_t f = irq_save();
        poll_controller();
        irq_restore(f);
    }
    if (ktail == khead) return -1;
    uint8_t c = kbuf[ktail % KBUF_SIZE];
    __asm__ volatile("" ::: "memory");
    ktail = ktail + 1;
    return c;
}

int keyboard_read_blocking(void) {
    for (;;) {
        int c = keyboard_getchar();
        if (c >= 0) return c;
        if (!ctrl_present) return -1; /* nothing will ever arrive */
        if (irq_mode && interrupts_enabled() && timer_ticks) {
            /* Atomically re-check and sleep: "sti; hlt" has no window in which an IRQ can
             * be taken between the check and the hlt (STI's one-instruction shadow). */
            __asm__ volatile("cli");
            if (khead == ktail) __asm__ volatile("sti; hlt" ::: "memory");
            else __asm__ volatile("sti");
            /* Watchdog: woke up (normally by the timer) with a keyboard byte sitting in the
             * controller that IRQ1 did not collect. A few in a row means IRQ1 routing is
             * broken (e.g. a MADT override the IOAPIC code missed): switch to polling. */
            uint8_t st = inb(STATUS);
            if (khead == ktail && (st & ST_OUT_FULL) && !(st & ST_AUX_DATA)) {
                if (++stale_wakeups >= 3) {
                    irq_mode = 0;
                    kprintf("\nps2kbd: IRQ1 does not seem to fire, falling back to polling\n");
                }
            } else {
                stale_wakeups = 0;
            }
        } else {
            /* Polling (keyboard_getchar polls the controller when !irq_mode or IF=0). With
             * IRQ1 registered but no timer to wake hlt, spin and apply the same watchdog. */
            if (irq_mode && interrupts_enabled()) {
                uint8_t st = inb(STATUS);
                if ((st & ST_OUT_FULL) && !(st & ST_AUX_DATA)) {
                    if (++stale_spins > 1000000) {
                        irq_mode = 0;
                        kprintf("\nps2kbd: IRQ1 does not seem to fire, falling back to polling\n");
                    }
                } else {
                    stale_spins = 0;
                }
            }
            cpu_pause();
        }
    }
}

int keyboard_using_irq(void) { return irq_mode; }

void keyboard_set_input_hook(void (*fn)(const char *s, unsigned n)) {
    uint64_t f = irq_save();
    if (fn) {
        /* Hand over what was typed before the terminal took the keyboard. */
        while (ktail != khead) {
            char c = (char)kbuf[ktail % KBUF_SIZE];
            ktail = ktail + 1;
            fn(&c, 1);
        }
    }
    input_hook = fn;
    irq_restore(f);
}

void keyboard_poll(void) {
    if (!ctrl_present) return;
    uint64_t f = irq_save();
    poll_controller();
    irq_restore(f);
}
