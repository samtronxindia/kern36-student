/* HID keyboards (Device Class Definition for HID 1.11; HID Usage Tables 1.4, chapter 10
 * "Keyboard/Keypad Page" and chapter 11 "LED Page").
 *
 * A keyboard has an interrupt IN endpoint; we keep one transfer queued on it and the device
 * completes it with a report whenever its state changes (SET_IDLE 0: no periodic repeats).
 *   - Boot protocol (interface subclass 1, protocol 1, appendix B): 8 bytes: modifier bits,
 *     a reserved byte, then up to 6 usage codes of the keys currently down. We select it
 *     with SET_PROTOCOL(0) and do not need the report descriptor.
 *   - Report protocol (keyboards without the boot interface, or "usbkbd=report"): the
 *     report descriptor is parsed (below) for the modifier bits, a key array and/or a key
 *     bitmap (n-key rollover), the report ID, and the LED output report.
 * Key presses are the codes that appear in a report and were not in the previous one; they
 * are translated exactly like the PS/2 driver does (US layout, same control characters,
 * same ANSI escape sequences) and handed to keyboard_inject(), so they reach the console
 * terminal (or the kernel shell) the same way PS/2 keys do. Keys do not repeat by
 * themselves in USB: typematic repeat is done here, from the timer tick. Caps/Num/Scroll
 * Lock are shared by all USB keyboards; their LEDs are set with SET_REPORT(output). */
#include "usb_internal.h"
#include <kernel/io.h>
#include <kernel/keyboard.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/string.h>
#include <kernel/vt.h>

#define HID_REQ_SET_REPORT 0x09
#define HID_REQ_SET_IDLE 0x0A
#define HID_REQ_SET_PROTOCOL 0x0B
#define REPEAT_DELAY_MS 500
#define REPEAT_PERIOD_MS 33           /* ~30 characters per second */
#define MAX_KEYS 32

#define LOCK_NUM 1
#define LOCK_CAPS 2
#define LOCK_SCROLL 4

/* Where things are in a report (report protocol), in bits after the report ID byte. */
struct kbd_layout {
    int report_id;                    /* 0: reports have no ID byte */
    int mod_bit[8];                   /* LeftCtrl..RightGUI (usages E0-E7), -1 if absent */
    int arr_off, arr_count, arr_size, arr_lmin, arr_umin;
    int bm_off, bm_count, bm_umin;
    int led_id, led_bit[3], led_bytes;  /* output report: Num, Caps, Scroll Lock */
};

struct hid_kbd {
    struct hid_kbd *next;
    struct usb_device *dev;
    struct usb_interface *intf;
    int dci, boot, has_leds, dead;
    struct kbd_layout L;
    struct usb_dma dma;               /* [0, 1024): report, [1024, ...): LED output */
    struct usb_xfer in, led;
    uint8_t mods, nprev, prev[MAX_KEYS];
    volatile int led_pending, led_busy, led_stuck;
    uint64_t led_start;               /* when the LED transfer was submitted */
    uint8_t led_sent;
    uint8_t rep_usage;
    uint64_t rep_next;
    uint32_t reports, errors;
};

static struct hid_kbd *kbds;
static uint8_t locks;                  /* shared by all USB keyboards */

/* ---- usage -> bytes, the same translation as kernel/drivers/ps2kbd.c ---- */
static const char map_lo[] = "abcdefghijklmnopqrstuvwxyz1234567890\n\x1b\b\t -=[]\\\\;'`,./";
static const char map_hi[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ!@#$%^&*()\n\x1b\b\t _+{}||:\"~<>?";
_Static_assert(sizeof map_lo - 1 == 0x39 - 4 && sizeof map_hi - 1 == 0x39 - 4, "usage map size");

static int nav_seq(uint8_t usage, char *out) {
    const char *s;
    switch (usage) {
    case 0x52: s = "\x1b[A"; break;    /* up */
    case 0x51: s = "\x1b[B"; break;    /* down */
    case 0x4F: s = "\x1b[C"; break;    /* right */
    case 0x50: s = "\x1b[D"; break;    /* left */
    case 0x4A: s = "\x1b[H"; break;    /* home */
    case 0x4D: s = "\x1b[F"; break;    /* end */
    case 0x49: s = "\x1b[2~"; break;   /* insert */
    case 0x4C: s = "\x1b[3~"; break;   /* delete */
    case 0x4B: s = "\x1b[5~"; break;   /* page up */
    case 0x4E: s = "\x1b[6~"; break;   /* page down */
    default: return 0;
    }
    int n = (int)strlen(s);
    memcpy(out, s, (size_t)n);
    return n;
}

/* Keypad 1..9, 0, '.' (usages 59-63): digits with Num Lock (and no Shift), else navigation. */
static const uint8_t keypad_nav[11] = { 0x4D, 0x51, 0x4E, 0x50, 0, 0x4F, 0x4A, 0x52, 0x4B, 0x49, 0x4C };

static int key_bytes(uint8_t usage, uint8_t mods, char *out) {
    int shift = (mods & 0x22) != 0, ctrl = (mods & 0x11) != 0;
    int n = nav_seq(usage, out);
    if (n) return n;
    if (usage >= 0x59 && usage <= 0x63) {
        int i = usage - 0x59;
        if ((locks & LOCK_NUM) && !shift) { out[0] = "1234567890."[i]; return 1; }
        return keypad_nav[i] ? nav_seq(keypad_nav[i], out) : 0;
    }
    switch (usage) {                    /* keypad keys the PS/2 driver passes through as is */
    case 0x54: out[0] = '/'; return 1;
    case 0x56: out[0] = '-'; return 1;
    case 0x57: out[0] = '+'; return 1;
    case 0x58: out[0] = '\n'; return 1;
    default: break;
    }
    char c = 0;
    if (usage >= 0x04 && usage < 0x39) c = shift ? map_hi[usage - 4] : map_lo[usage - 4];
    else if (usage == 0x64) c = shift ? '|' : '\\';     /* ISO key next to left Shift */
    else if (usage == 0x55) c = '*';                    /* keypad * */
    if (!c) return 0;                                   /* F-keys, PrintScreen, ... ignored */
    if ((locks & LOCK_CAPS) && ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) c ^= 0x20;
    if (ctrl) {
        if ((c >= 'a' && c <= 'z') || (c >= '@' && c <= '_')) c &= 0x1F;
        else if (c == '?') c = 0x7F;
        else return 0;
    }
    out[0] = c;
    return 1;
}

/* ---- LEDs ---- */
static void led_done(struct usb_xfer *x) {              /* interrupt context */
    struct hid_kbd *k = x->ctx;
    k->led_busy = 0;
    if (!x->status || x->status == USB_ENODEV || x->status == USB_ESHUTDOWN) return;
    if (x->status == USB_EIO && !x->cc) {
        /* Never reached the device: skipped by a recovery of EP0 (xhci.c set_deq). Again. */
        k->led_pending = 1;
        return;
    }
    /* Some keyboards have no LEDs and STALL SET_REPORT, a few never answer it (the tick
     * notices, usbd aborts it: -ETIMEDOUT): stop trying. EP0 is halted in the controller
     * after a stall; usbd resets it. */
    k->has_leds = 0;
    k->intf->needs_recover = 1;
    usb_wake_usbd();
}

static void send_leds(struct hid_kbd *k) {              /* interrupts disabled */
    if (!k->led_pending || k->led_busy || k->dead || k->dev->gone) return;
    if (!k->has_leds) { k->led_pending = 0; return; }
    uint8_t *b = (uint8_t *)k->dma.virt + 1024;
    int n = 0, id = 0;
    memset(b, 0, 16);
    if (k->boot) {
        b[0] = locks & 7;
        n = 1;
    } else {
        id = k->L.led_id;
        int base = 0;
        if (id) { b[0] = (uint8_t)id; base = 8; }
        for (int i = 0; i < 3; i++) {
            if (k->L.led_bit[i] < 0 || !(locks & (1 << i))) continue;
            int bit = base + k->L.led_bit[i];
            if (bit / 8 < 16) b[bit / 8] |= (uint8_t)(1u << (bit % 8));
        }
        n = (id ? 1 : 0) + k->L.led_bytes;
        if (n > 16) n = 16;
    }
    struct usb_xfer *x = &k->led;
    memset(x, 0, sizeof *x);
    x->dev = k->dev;
    x->dci = 1;
    x->control = 1;
    x->setup.bmRequestType = USB_RT_CLASS | USB_RT_INTF;
    x->setup.bRequest = HID_REQ_SET_REPORT;
    x->setup.wValue = (uint16_t)(2u << 8 | (unsigned)id);     /* output report */
    x->setup.wIndex = k->intf->num;
    x->setup.wLength = (uint16_t)n;
    x->buf = b;
    x->buf_phys = k->dma.phys + 1024;
    x->len = (uint32_t)n;
    x->complete = led_done;
    x->ctx = k;
    int r = xhci_submit(x);
    if (r == 0) { k->led_busy = 1; k->led_pending = 0; k->led_sent = locks; k->led_start = usb_now_ms(); }
    else if (r != USB_EBUSY) k->led_pending = 0;               /* EP0 busy: retried next tick */
}

static void locks_changed(void) {
    for (struct hid_kbd *k = kbds; k; k = k->next) {
        k->led_pending = 1;
        send_leds(k);
    }
}

/* ---- reports ---- */
static uint32_t get_bits(const uint8_t *r, int nbytes, int off, int size) {
    uint32_t v = 0;
    for (int i = 0; i < size; i++) {
        int bit = off + i;
        if (bit / 8 >= nbytes) break;
        if (r[bit / 8] & (1u << (bit % 8))) v |= 1u << i;
    }
    return v;
}

/* A console switch key (<kernel/vt.h>)? Usages F1..F12 are 0x3A..0x45, Right 0x4F, Left
 * 0x50; keypad 4/6 count as arrows with Num Lock off. Modifier bits: Ctrl 0x11, Shift 0x22,
 * Alt 0x44, GUI 0x88. Every report carries the whole modifier state, so a released Alt
 * can never stay "stuck" here. */
static int vt_action(uint8_t usage, uint8_t mods) {
    int key = 0;
    if (usage >= 0x3A && usage <= 0x45) key = usage - 0x3A + 1;
    else if (usage == 0x50 || (usage == 0x5C && !(locks & LOCK_NUM))) key = VTKEY_LEFT;
    else if (usage == 0x4F || (usage == 0x5E && !(locks & LOCK_NUM))) key = VTKEY_RIGHT;
    if (!key) return 0;
    unsigned m = (mods & 0x11 ? VTMOD_CTRL : 0) | (mods & 0x22 ? VTMOD_SHIFT : 0) |
                 (mods & 0x44 ? VTMOD_ALT : 0) | (mods & 0x88 ? VTMOD_GUI : 0);
    return vt_key_action(key, m);
}

static void press(struct hid_kbd *k, uint8_t usage) {
    switch (usage) {
    case 0x39: locks ^= LOCK_CAPS; locks_changed(); return;
    case 0x53: locks ^= LOCK_NUM; locks_changed(); return;
    case 0x47: locks ^= LOCK_SCROLL; locks_changed(); return;
    default: break;
    }
    if (usage >= 0xE0) return;
    int a = vt_action(usage, k->mods);
    if (a) {                                            /* switch consoles; no repeat */
        k->rep_usage = 0;
        keyboard_switch(a);
        return;
    }
    char buf[8];
    int n = key_bytes(usage, k->mods, buf);
    if (n) keyboard_inject(buf, (unsigned)n);
    k->rep_usage = n ? usage : 0;
    k->rep_next = usb_now_ms() + REPEAT_DELAY_MS;
}

/* Returns the number of keys, or -1 for a report to ignore (other report ID, rollover). */
static int decode(struct hid_kbd *k, const uint8_t *r, int n, uint8_t *mods, uint8_t *keys) {
    int nk = 0;
    if (k->boot) {
        if (n < 3) return -1;
        *mods = r[0];
        for (int i = 2; i < n && i < 8; i++) {
            if (r[i] == 0x01) return -1;          /* ErrorRollOver: too many keys, keep state */
            if (r[i] >= 0x04) keys[nk++] = r[i];
        }
        return nk;
    }
    const struct kbd_layout *L = &k->L;
    if (L->report_id) {
        if (n < 1 || r[0] != L->report_id) return -1;
        r++;
        n--;
    }
    *mods = 0;
    for (int i = 0; i < 8; i++)
        if (L->mod_bit[i] >= 0 && get_bits(r, n, L->mod_bit[i], 1)) *mods |= (uint8_t)(1u << i);
    for (int i = 0; i < L->arr_count; i++) {
        uint32_t v = get_bits(r, n, L->arr_off + i * L->arr_size, L->arr_size);
        int u = L->arr_umin + (int)v - L->arr_lmin;
        if (v == 0 && L->arr_lmin == 0) continue;
        if (u == 0x01) return -1;
        if (u >= 0x04 && u < 0xE0 && nk < MAX_KEYS) keys[nk++] = (uint8_t)u;
    }
    for (int i = 0; i < L->bm_count; i++) {
        int u = L->bm_umin + i;
        if (u >= 0x04 && u < 0xE0 && nk < MAX_KEYS && get_bits(r, n, L->bm_off + i, 1)) keys[nk++] = (uint8_t)u;
    }
    return nk;
}

static void handle_report(struct hid_kbd *k, const uint8_t *r, int n) {
    uint8_t keys[MAX_KEYS], mods = 0;
    int nk = decode(k, r, n, &mods, keys);
    if (nk < 0) return;
    k->reports++;
    k->mods = mods;
    for (int i = 0; i < nk; i++) {
        int was = 0;
        for (int j = 0; j < k->nprev; j++) if (k->prev[j] == keys[i]) was = 1;
        if (!was) press(k, keys[i]);
    }
    /* The repeating key was released: stop repeating. */
    if (k->rep_usage) {
        int down = 0;
        for (int i = 0; i < nk; i++) if (keys[i] == k->rep_usage) down = 1;
        if (!down) k->rep_usage = 0;
    }
    memcpy(k->prev, keys, (size_t)nk);
    k->nprev = (uint8_t)nk;
}

static void submit_in(struct hid_kbd *k);

static void report_done(struct usb_xfer *x) {          /* interrupt context */
    struct hid_kbd *k = x->ctx;
    if (k->dead || x->status == USB_ENODEV || x->status == USB_ESHUTDOWN) return;
    if (x->status) {
        k->errors++;
        k->rep_usage = 0;
        k->intf->needs_recover = 1;                       /* usbd clears the halt, re-arms */
        usb_wake_usbd();
        return;
    }
    k->errors = 0;                                        /* counts consecutive failures */
    handle_report(k, k->dma.virt, (int)x->actual);
    submit_in(k);
}

static void submit_in(struct hid_kbd *k) {
    struct usb_xfer *x = &k->in;
    memset(x, 0, sizeof *x);
    x->dev = k->dev;
    x->dci = (uint8_t)k->dci;
    x->dir_in = 1;
    x->buf = k->dma.virt;
    x->buf_phys = k->dma.phys;
    uint32_t mps = k->dev->ep[k->dci].maxp & 0x7FF;
    x->len = mps > 64 || mps == 0 ? 64 : mps;
    x->complete = report_done;
    x->ctx = k;
    int r = xhci_submit(x);
    if (r && r != USB_ENODEV && r != USB_ESHUTDOWN) {
        k->errors++;                                      /* bounded by hid_recover */
        k->intf->needs_recover = 1;
        usb_wake_usbd();
    }
}

void hid_tick(uint64_t now) {                           /* interrupts disabled */
    for (struct hid_kbd *k = kbds; k; k = k->next) {
        if (k->dead) continue;
        if (k->rep_usage && now >= k->rep_next) {
            char buf[8];
            int n = key_bytes(k->rep_usage, k->mods, buf);
            if (n) keyboard_inject(buf, (unsigned)n);
            k->rep_next = (now - k->rep_next > 100 ? now : k->rep_next) + REPEAT_PERIOD_MS;
        }
        if (k->led_pending) send_leds(k);
        /* An LED update must not occupy EP0 for ever (a device that never answers it):
         * after 2 s usbd aborts it (hid_recover), it cannot be done from here. */
        if (k->led_busy && !k->led_stuck && now - k->led_start > 2000) {
            k->led_stuck = 1;
            k->intf->needs_recover = 1;
            usb_wake_usbd();
        }
    }
}

/* ---- report descriptor parser (HID 1.11 6.2.2) ---- */
static int parse_report_desc(const uint8_t *p, int len, struct kbd_layout *L) {
    struct glob { uint32_t page; int32_t lmin, lmax; uint32_t size, count, id; } g, stack[4];
    int sp = 0;
    uint32_t usages[16], nus = 0, umin = 0, umax = 0;
    int have_min = 0, have_max = 0, depth = 0, kbd_depth = -1, found = 0;
    struct { uint32_t id, in_bits, out_bits; } ids[16];
    int nids = 0;
    memset(&g, 0, sizeof g);
    memset(L, 0, sizeof *L);
    for (int i = 0; i < 8; i++) L->mod_bit[i] = -1;
    for (int i = 0; i < 3; i++) L->led_bit[i] = -1;
    L->led_id = -1;
    L->report_id = -1;
    for (int i = 0; i < len; ) {
        uint8_t b = p[i];
        if (b == 0xFE) {                                   /* long item */
            if (i + 2 >= len) break;
            i += 3 + p[i + 1];
            continue;
        }
        int sz = (b & 3) == 3 ? 4 : (b & 3), type = (b >> 2) & 3, tag = b >> 4;
        if (i + 1 + sz > len) break;
        uint32_t u = 0;
        for (int k = 0; k < sz; k++) u |= (uint32_t)p[i + 1 + k] << (8 * k);
        int32_t sv = (int32_t)u;
        if (sz == 1) sv = (int8_t)u;
        else if (sz == 2) sv = (int16_t)u;
        i += 1 + sz;
        if (type == 1) {                                   /* global */
            switch (tag) {
            case 0: g.page = u; break;
            case 1: g.lmin = sv; break;
            case 2: g.lmax = sv; break;
            case 7: g.size = u; break;
            case 8: g.id = u; break;
            case 9: g.count = u; break;
            case 10: if (sp < 4) stack[sp++] = g; break;
            case 11: if (sp > 0) g = stack[--sp]; break;
            default: break;
            }
            continue;
        }
        if (type == 2) {                                   /* local */
            if (tag == 0 && nus < 16) usages[nus++] = sz == 4 ? u : (g.page << 16) | u;
            else if (tag == 1) { umin = sz == 4 ? u : (g.page << 16) | u; have_min = 1; }
            else if (tag == 2) { umax = sz == 4 ? u : (g.page << 16) | u; have_max = 1; }
            continue;
        }
        if (type != 0) continue;
        /* main item */
        int slot = -1;
        for (int k = 0; k < nids; k++) if (ids[k].id == g.id) slot = k;
        if (slot < 0 && nids < 16) { slot = nids++; ids[slot].id = g.id; ids[slot].in_bits = ids[slot].out_bits = 0; }
        uint32_t bits = g.size * g.count;
        if (tag == 10) {                                   /* Collection */
            uint32_t us = nus ? usages[0] : (g.page << 16);
            if (u == 1 && us == ((1u << 16) | 6) && kbd_depth < 0) kbd_depth = depth;   /* Generic Desktop / Keyboard */
            depth++;
        } else if (tag == 12) {                            /* End Collection */
            if (depth > 0) depth--;
            if (kbd_depth >= 0 && depth <= kbd_depth) kbd_depth = -1;      /* left the keyboard collection */
        } else if ((tag == 8 || tag == 9) && slot >= 0) {  /* Input / Output */
            uint32_t *off = tag == 8 ? &ids[slot].in_bits : &ids[slot].out_bits;
            int constant = u & 1, variable = (u >> 1) & 1;
            uint32_t page = nus ? usages[0] >> 16 : have_min ? umin >> 16 : g.page;
            if (kbd_depth >= 0 && !constant && page == 7 && tag == 8 &&
                (L->report_id < 0 || L->report_id == (int)g.id)) {
                if (variable && g.size == 1) {
                    for (uint32_t c = 0; c < g.count; c++) {
                        uint32_t us = nus ? usages[c < nus ? c : nus - 1] & 0xFFFF : (umin & 0xFFFF) + c;
                        if (us >= 0xE0 && us <= 0xE7) L->mod_bit[us - 0xE0] = (int)(*off + c);
                    }
                    if (have_min && (umin & 0xFFFF) < 0xE0 && !L->bm_count) {
                        L->bm_off = (int)*off;
                        L->bm_umin = (int)(umin & 0xFFFF);
                        L->bm_count = (int)g.count;
                    }
                } else if (!variable && g.size >= 1 && g.size <= 16 && !L->arr_count) {
                    L->arr_off = (int)*off;
                    L->arr_count = (int)(g.count > MAX_KEYS ? MAX_KEYS : g.count);
                    L->arr_size = (int)g.size;
                    L->arr_lmin = g.lmin;
                    L->arr_umin = have_min ? (int)(umin & 0xFFFF) : 0;
                }
                L->report_id = (int)g.id;
                found = 1;
            } else if (tag == 9 && page == 8 && variable && g.size == 1 && !constant) {
                for (uint32_t c = 0; c < g.count; c++) {
                    uint32_t us = nus ? usages[c < nus ? c : nus - 1] & 0xFFFF : (umin & 0xFFFF) + c;
                    if (us >= 1 && us <= 3) { L->led_bit[us - 1] = (int)(*off + c); L->led_id = (int)g.id; }
                }
            }
            *off += bits;
        }
        nus = 0;
        have_min = have_max = 0;
        umin = umax = 0;
    }
    (void)have_max;
    (void)umax;
    if (!found || (!L->arr_count && !L->bm_count)) return -1;
    if (L->report_id < 0) L->report_id = 0;
    if (L->led_id >= 0) {
        for (int k = 0; k < nids; k++) if ((int)ids[k].id == L->led_id) L->led_bytes = (int)((ids[k].out_bits + 7) / 8);
    } else {
        L->led_id = 0;
    }
    return 0;
}

/* ---- driver ---- */
static int hid_probe(struct usb_interface *in) {
    struct usb_device *d = in->dev;
    if (in->sub == 1 && in->proto != 1) return -1;          /* boot mouse */
    const struct usb_ep_info *ep = NULL;
    for (int i = 0; i < in->nep; i++)
        if ((in->ep[i].attr & 3) == USB_EP_INTR && (in->ep[i].addr & 0x80)) { ep = &in->ep[i]; break; }
    if (!ep) return -1;
    int boot_capable = in->sub == 1 && in->proto == 1;
    /* One keyboard per device. Many keyboards have a second HID interface that repeats the
     * keys in another format (n-key rollover) once the host asks for it; driving both
     * could type every key twice. The first interface bound wins (normally interface 0,
     * the boot one); the others are left alone. */
    for (int i = 0; i < d->nintf; i++)
        if (&d->intf[i] != in && d->intf[i].driver == &usb_hid_driver) {
            USB_DBG("usb %s: HID interface %u: the device already has a keyboard interface\n", d->path, in->num);
            return -1;
        }
    struct kbd_layout L;
    int boot = boot_capable && !usb_kbd_force_report, parsed = 0;
    if (!boot) {
        uint16_t rlen = 0;
        for (const uint8_t *p = in->extra; p + 2 <= in->extra + in->extra_len && p[0] >= 2; p += p[0]) {
            if (p[1] == USB_DT_INTERFACE) break;
            if (p[1] == USB_DT_HID && p[0] >= 9 && p[6] == USB_DT_REPORT) { rlen = (uint16_t)(p[7] | p[8] << 8); break; }
        }
        if (rlen) {
            if (rlen > 2048) rlen = 2048;
            uint8_t *rd = kmalloc(rlen);
            if (!rd) return -1;
            int r = usb_control(d, USB_RT_IN | USB_RT_STD | USB_RT_INTF, USB_REQ_GET_DESCRIPTOR,
                                USB_DT_REPORT << 8, in->num, rd, rlen, 5000);
            parsed = r > 0 && parse_report_desc(rd, r, &L) == 0;
            kfree(rd);
        }
        if (!parsed) {
            if (!boot_capable) {
                USB_DBG("usb %s: HID interface %u is not a keyboard\n", d->path, in->num);
                return -1;                                  /* mouse, tablet, gamepad...: left alone */
            }
            kprintf("usb %s: report descriptor not understood, using the boot protocol\n", d->path);
            boot = 1;
        }
    }
    /* SET_PROTOCOL exists only on boot-capable interfaces (HID 7.2.6); SET_IDLE(0): report
     * only on change (7.2.4). Both may STALL on odd devices: harmless. */
    if (boot_capable)
        usb_control(d, USB_RT_CLASS | USB_RT_INTF, HID_REQ_SET_PROTOCOL, boot ? 0 : 1, in->num, NULL, 0, 1000);
    usb_control(d, USB_RT_CLASS | USB_RT_INTF, HID_REQ_SET_IDLE, 0, in->num, NULL, 0, 1000);
    struct hid_kbd *k = kzalloc(sizeof *k);
    if (!k) return -1;
    if (usb_dma_alloc(d->hc, &k->dma, 1)) { kfree(k); return -1; }
    k->dev = d;
    k->intf = in;
    k->dci = usb_ep_dci(ep->addr);
    k->boot = boot;
    if (!boot) k->L = L;
    k->has_leds = boot || L.led_bit[0] >= 0 || L.led_bit[1] >= 0 || L.led_bit[2] >= 0;
    in->drvdata = k;
    if (boot) {
        kprintf("usb %s: keyboard (boot protocol)\n", d->path);
    } else {
        kprintf("usb %s: keyboard (report protocol, report ID %d: %d-key array, %d-key bitmap, %d modifiers%s)\n",
                d->path, L.report_id, L.arr_count, L.bm_count,
                (L.mod_bit[0] >= 0) + (L.mod_bit[1] >= 0) + (L.mod_bit[2] >= 0) + (L.mod_bit[3] >= 0) +
                (L.mod_bit[4] >= 0) + (L.mod_bit[5] >= 0) + (L.mod_bit[6] >= 0) + (L.mod_bit[7] >= 0),
                k->has_leds ? ", LEDs" : "");
    }
    uint64_t f = irq_save();
    k->next = kbds;
    kbds = k;
    k->led_pending = 1;                                     /* show the current lock state */
    send_leds(k);
    submit_in(k);
    irq_restore(f);
    return 0;
}

static void hid_disconnect(struct usb_interface *in) {
    struct hid_kbd *k = in->drvdata;
    if (!k) return;
    uint64_t f = irq_save();
    k->dead = 1;
    for (struct hid_kbd **pp = &kbds; *pp; pp = &(*pp)->next)
        if (*pp == k) { *pp = k->next; break; }
    irq_restore(f);
    usb_dma_free(&k->dma);
    kfree(k);
}

/* usbd, after an error on the interrupt endpoint or a failed LED update. */
static void hid_recover(struct usb_interface *in) {
    struct hid_kbd *k = in->drvdata;
    if (!k || in->dev->gone) return;
    if (k->led_stuck) {
        if (k->led_busy) xhci_cancel(&k->led);              /* completes it: led_done */
        k->led_stuck = 0;
    }
    xhci_ep_recover(in->dev, 1);                            /* EP0, if a SET_REPORT stalled */
    if (k->errors > 100) {
        kprintf("usb %s: keyboard keeps failing (%u errors), giving up on it\n", in->dev->path, k->errors);
        return;
    }
    uint64_t f = irq_save();
    int busy = in->dev->ep[k->dci].cur != NULL;
    irq_restore(f);
    if (busy) return;
    usb_clear_halt(in->dev, k->dci);
    f = irq_save();
    if (!in->dev->ep[k->dci].cur) submit_in(k);
    irq_restore(f);
}

static const struct usb_device_id hid_ids[] = { { 0, 0, 0x03, -1, -1 }, USB_ID_END };
const struct usb_driver usb_hid_driver = {
    .name = "hid-kbd", .ids = hid_ids, .probe = hid_probe, .disconnect = hid_disconnect, .recover = hid_recover,
};
