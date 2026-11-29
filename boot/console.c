/* console.c - progress/error output for the loader.
 *
 * Before ExitBootServices everything goes to the UEFI text console (ConOut). On the Nitro 5
 * that is the only output there is (no UART), so every step and every error is printed
 * there. OVMF additionally mirrors ConOut to the serial port, which is how the QEMU logs
 * show loader output.
 *
 * After ExitBootServices ConOut must not be used (UEFI 2.10 s7.4.6), so the last lines go
 * to COM1 only if a 16550 answers the scratch-register probe.
 *
 * Format directives: %s %c %d %u %x %X %p %r (EFI_STATUS as a name) and %%, with optional
 * '0' flag, width and an 'l'/'ll' modifier meaning a 64-bit argument. NB: on this (LLP64)
 * target `long` is 32 bits, so 64-bit values must be passed as uint64_t with %l.
 */
#include "loader.h"

static EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *con;

void con_init(void) {
    con = g_st->con_out;
    if (!con) return;
    /* Mode 0 (80x25) is mandatory; keep whatever the firmware set (often larger). */
    con->set_attribute(con, EFI_LIGHTGRAY | (EFI_BLACK << 4));
    con->clear_screen(con); /* drop the vendor logo so our text is readable */
    con->enable_cursor(con, 0);
}

void con_color(UINTN attr) {
    if (con) con->set_attribute(con, attr);
}

/* Buffered UCS-2 output; '\n' becomes CRLF as the console expects. */
struct cbuf { CHAR16 b[256]; unsigned n; };

static void cflush(struct cbuf *c) {
    c->b[c->n] = 0;
    if (con && c->n) con->output_string(con, c->b);
    c->n = 0;
}

static void cput(struct cbuf *c, char ch) {
    if (c->n >= sizeof c->b / sizeof c->b[0] - 3) cflush(c);
    if (ch == '\n') c->b[c->n++] = '\r';
    c->b[c->n++] = (CHAR16)(uint8_t)ch;
    if (ch == '\n') cflush(c);
}

static void cnum(struct cbuf *c, uint64_t v, unsigned base, int upper, int neg, int width,
                 int zero) {
    char tmp[24];
    int n = 0;
    const char *dig = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    do { tmp[n++] = dig[v % base]; v /= base; } while (v);
    int total = n + neg;
    if (!zero) for (int i = total; i < width; i++) cput(c, ' ');
    if (neg) cput(c, '-');
    if (zero) for (int i = total; i < width; i++) cput(c, '0');
    while (n) cput(c, tmp[--n]);
}

const char *efi_status_str(EFI_STATUS s) {
    switch (s) {
    case EFI_SUCCESS:            return "EFI_SUCCESS";
    case EFI_LOAD_ERROR:         return "EFI_LOAD_ERROR";
    case EFI_INVALID_PARAMETER:  return "EFI_INVALID_PARAMETER";
    case EFI_UNSUPPORTED:        return "EFI_UNSUPPORTED";
    case EFI_BAD_BUFFER_SIZE:    return "EFI_BAD_BUFFER_SIZE";
    case EFI_BUFFER_TOO_SMALL:   return "EFI_BUFFER_TOO_SMALL";
    case EFI_NOT_READY:          return "EFI_NOT_READY";
    case EFI_DEVICE_ERROR:       return "EFI_DEVICE_ERROR";
    case EFI_OUT_OF_RESOURCES:   return "EFI_OUT_OF_RESOURCES";
    case EFI_VOLUME_CORRUPTED:   return "EFI_VOLUME_CORRUPTED";
    case EFI_NO_MEDIA:           return "EFI_NO_MEDIA";
    case EFI_NOT_FOUND:          return "EFI_NOT_FOUND";
    case EFI_ACCESS_DENIED:      return "EFI_ACCESS_DENIED";
    case EFI_ABORTED:            return "EFI_ABORTED";
    case EFI_SECURITY_VIOLATION: return "EFI_SECURITY_VIOLATION";
    default:                     return 0;
    }
}

void con_vprintf(const char *fmt, va_list ap) {
    struct cbuf c;
    c.n = 0;
    for (; *fmt; fmt++) {
        if (*fmt != '%') { cput(&c, *fmt); continue; }
        fmt++;
        int zero = 0, width = 0, lng = 0;
        if (*fmt == '0') { zero = 1; fmt++; }
        while (*fmt >= '0' && *fmt <= '9') width = width * 10 + (*fmt++ - '0');
        while (*fmt == 'l') { lng = 1; fmt++; }
        switch (*fmt) {
        case 's': {
            const char *s = va_arg(ap, const char *);
            if (!s) s = "(null)";
            int len = (int)strlen(s);
            for (int i = len; i < width; i++) cput(&c, ' ');
            while (*s) cput(&c, *s++);
            break;
        }
        case 'c': cput(&c, (char)va_arg(ap, int)); break;
        case 'd': {
            int64_t v = lng ? va_arg(ap, int64_t) : va_arg(ap, int32_t);
            cnum(&c, v < 0 ? 0 - (uint64_t)v : (uint64_t)v, 10, 0, v < 0, width, zero);
            break;
        }
        case 'u': case 'x': case 'X': {
            uint64_t v = lng ? va_arg(ap, uint64_t) : va_arg(ap, uint32_t);
            cnum(&c, v, *fmt == 'u' ? 10 : 16, *fmt == 'X', 0, width, zero);
            break;
        }
        case 'p':
            cput(&c, '0'); cput(&c, 'x');
            cnum(&c, (uint64_t)(uintptr_t)va_arg(ap, void *), 16, 0, 0, 16, 1);
            break;
        case 'r': {
            EFI_STATUS s = va_arg(ap, EFI_STATUS);
            const char *n = efi_status_str(s);
            if (n) { while (*n) cput(&c, *n++); }
            else { cput(&c, '0'); cput(&c, 'x'); cnum(&c, s, 16, 0, 0, 0, 0); }
            break;
        }
        case '%': cput(&c, '%'); break;
        case 0: fmt--; break;
        default: cput(&c, '%'); cput(&c, *fmt); break;
        }
    }
    cflush(&c);
}

void con_printf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    con_vprintf(fmt, ap);
    va_end(ap);
}

__attribute__((noreturn)) void fatal(EFI_STATUS st, const char *fmt, ...) {
    va_list ap;
    con_color(EFI_LIGHTRED | (EFI_BLACK << 4));
    con_printf("\nFATAL: ");
    va_start(ap, fmt);
    con_vprintf(fmt, ap);
    va_end(ap);
    con_printf("\n");
    if (st) con_printf("       (status %r)\n", st);
    con_color(EFI_LIGHTGRAY | (EFI_BLACK << 4));
    con_printf("kern36 cannot boot. Press any key to return to the firmware.\n");

    /* Wait for a key forever (the watchdog is already disabled, so the firmware will not
     * reset us behind the user's back while they read the message). Poll instead of
     * WaitForEvent so a broken ConIn cannot make us return immediately. */
    EFI_SIMPLE_TEXT_INPUT_PROTOCOL *in = g_st->con_in;
    if (in) {
        EFI_INPUT_KEY k;
        while (in->read_key_stroke(in, &k) == EFI_SUCCESS) { /* drain typed-ahead keys */ }
        for (;;) {
            if (in->read_key_stroke(in, &k) == EFI_SUCCESS) break;
            g_bs->stall(50 * 1000);
        }
    } else {
        for (;;) g_bs->stall(1000 * 1000);
    }
    g_bs->exit(g_image, st ? st : EFI_LOAD_ERROR, 0, 0);
    for (;;) __asm__ volatile("cli; hlt");
}

/* ---- COM1, polled, used only after ExitBootServices ---- */
#define COM1 0x3f8
static int com1_ok;

static inline void outb(uint16_t port, uint8_t v) {
    __asm__ volatile("outb %0, %1" : : "a"(v), "Nd"(port));
}
static inline uint8_t inb(uint16_t port) {
    uint8_t v;
    __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

void early_serial_init(void) {
    /* Scratch register (offset 7) round-trip: absent hardware reads back 0xFF. Writing to
     * an unclaimed I/O port is harmless on x86. Baud/format are left as the firmware set
     * them (on OVMF: 115200 8N1); we never reprogram a UART we did not probe. */
    outb(COM1 + 7, 0x5a);
    if (inb(COM1 + 7) != 0x5a) return;
    outb(COM1 + 7, 0xa5);
    if (inb(COM1 + 7) != 0xa5) return;
    com1_ok = 1;
}

static void com1_putc(char ch) {
    /* Bounded wait for THR empty (LSR bit 5) so a wedged UART cannot hang the boot. */
    for (int i = 0; i < 100000 && !(inb(COM1 + 5) & 0x20); i++) { }
    outb(COM1, (uint8_t)ch);
}

void early_serial_puts(const char *s) {
    if (!com1_ok) return;
    for (; *s; s++) {
        if (*s == '\n') com1_putc('\r');
        com1_putc(*s);
    }
}

void early_serial_hex(uint64_t v) {
    char b[19];
    b[0] = '0'; b[1] = 'x'; b[18] = 0;
    for (int i = 0; i < 16; i++) b[17 - i] = "0123456789abcdef"[(v >> (i * 4)) & 0xf];
    early_serial_puts(b);
}
