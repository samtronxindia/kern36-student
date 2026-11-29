/* lsusb - list USB devices (k36_kinfo K36_KINFO_USB / K36_KINFO_USB_DESC).
 *   lsusb          one line per root hub and device
 *   lsusb -t       as a tree (root hub, then devices by port path)
 *   lsusb -v       also decode each device's descriptors
 *   lsusb -s       resource counters (DMA pages, device structs) for tests */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <err.h>
#include <k36_kinfo.h>
#include "util.h"

static const char *class_name(int c) {
    switch (c) {
    case 0x00: return "(defined at interface level)";
    case 0x01: return "Audio";
    case 0x02: return "Communications";
    case 0x03: return "Human Interface Device";
    case 0x05: return "Physical";
    case 0x06: return "Image";
    case 0x07: return "Printer";
    case 0x08: return "Mass Storage";
    case 0x09: return "Hub";
    case 0x0A: return "CDC Data";
    case 0x0B: return "Smart Card";
    case 0x0E: return "Video";
    case 0x10: return "Audio/Video";
    case 0xE0: return "Wireless";
    case 0xEF: return "Miscellaneous";
    case 0xFE: return "Application Specific";
    case 0xFF: return "Vendor Specific";
    default: return "";
    }
}

static int hexval(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int unhex(const char *s, unsigned char *out, int cap) {
    int n = 0;
    while (s[0] && s[1] && n < cap) {
        int a = hexval(s[0]), b = hexval(s[1]);
        if (a < 0 || b < 0) break;
        out[n++] = (unsigned char)(a << 4 | b);
        s += 2;
    }
    return n;
}

static char *strings_text;   /* K36_KINFO_USB_DESC, for string lookups */

static const char *lookup_string(const char *bus, const char *addr, int index) {
    static char out[128];
    if (!index || !strings_text) return "";
    const char *p = strings_text;
    while (*p) {
        const char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        char line[256];
        if (len < sizeof line && p[0] != '#') {
            memcpy(line, p, len);
            line[len] = 0;
            char *c[5];
            if (split_cols(line, c, 5) == 5 && !strcmp(c[0], bus) && !strcmp(c[1], addr) &&
                !strcmp(c[2], "string") && atoi(c[3]) == index) {
                snprintf(out, sizeof out, "%s", c[4]);
                return out;
            }
        }
        if (!e) break;
        p = e + 1;
    }
    return "";
}

static unsigned w16(const unsigned char *p) { return (unsigned)(p[0] | p[1] << 8); }

static void decode_device(const char *bus, const char *addr, const unsigned char *d, int n) {
    if (n < 18) return;
    printf("Device Descriptor:\n");
    printf("  bLength            %5u\n", d[0]);
    printf("  bDescriptorType    %5u\n", d[1]);
    printf("  bcdUSB             %2x.%02x\n", d[3], d[2]);
    printf("  bDeviceClass       %5u %s\n", d[4], class_name(d[4]));
    printf("  bDeviceSubClass    %5u\n", d[5]);
    printf("  bDeviceProtocol    %5u\n", d[6]);
    printf("  bMaxPacketSize0    %5u\n", d[7]);
    printf("  idVendor          0x%04x\n", w16(d + 8));
    printf("  idProduct         0x%04x\n", w16(d + 10));
    printf("  bcdDevice          %2x.%02x\n", d[13], d[12]);
    printf("  iManufacturer      %5u %s\n", d[14], lookup_string(bus, addr, d[14]));
    printf("  iProduct           %5u %s\n", d[15], lookup_string(bus, addr, d[15]));
    printf("  iSerial            %5u %s\n", d[16], lookup_string(bus, addr, d[16]));
    printf("  bNumConfigurations %5u\n", d[17]);
}

static const char *ep_type[] = { "Control", "Isochronous", "Bulk", "Interrupt" };

static void decode_config(const unsigned char *c, int n) {
    int i = 0;
    while (i + 2 <= n) {
        int len = c[i], type = c[i + 1];
        if (len < 2 || i + len > n) break;
        const unsigned char *p = c + i;
        switch (type) {
        case 2:
            if (len < 9) break;
            printf("  Configuration Descriptor:\n");
            printf("    wTotalLength      0x%04x\n", w16(p + 2));
            printf("    bNumInterfaces    %5u\n", p[4]);
            printf("    bConfigurationValue %3u\n", p[5]);
            printf("    bmAttributes       0x%02x%s%s\n", p[7], (p[7] & 0x40) ? " Self Powered" : "",
                   (p[7] & 0x20) ? " Remote Wakeup" : "");
            printf("    MaxPower          %5umA\n", p[8] * 2);
            break;
        case 4:
            if (len < 9) break;
            printf("    Interface Descriptor:\n");
            printf("      bInterfaceNumber  %5u\n", p[2]);
            printf("      bAlternateSetting %5u\n", p[3]);
            printf("      bNumEndpoints     %5u\n", p[4]);
            printf("      bInterfaceClass   %5u %s\n", p[5], class_name(p[5]));
            printf("      bInterfaceSubClass %4u\n", p[6]);
            printf("      bInterfaceProtocol %4u\n", p[7]);
            break;
        case 5:
            if (len < 7) break;
            printf("      Endpoint Descriptor:\n");
            printf("        bEndpointAddress  0x%02x  EP %u %s\n", p[2], p[2] & 15, (p[2] & 0x80) ? "IN" : "OUT");
            printf("        bmAttributes      %5u  %s\n", p[3], ep_type[p[3] & 3]);
            printf("        wMaxPacketSize   0x%04x  %u bytes%s\n", w16(p + 4), w16(p + 4) & 0x7FF,
                   (w16(p + 4) >> 11) & 3 ? " (+ high-bandwidth)" : "");
            printf("        bInterval         %5u\n", p[6]);
            break;
        case 0x30:
            if (len < 6) break;
            printf("        SuperSpeed Endpoint Companion: bMaxBurst %u, bmAttributes 0x%02x, wBytesPerInterval %u\n",
                   p[2], p[3], w16(p + 4));
            break;
        case 0x21:
            if (len < 9) break;
            printf("      HID Descriptor: bcdHID %x.%02x, country %u, %u descriptor(s), report descriptor %u bytes\n",
                   p[3], p[2], p[4], p[5], w16(p + 7));
            break;
        case 0x0B:
            if (len < 8) break;
            printf("    Interface Association: first %u, count %u, class %u\n", p[2], p[3], p[4]);
            break;
        default:
            printf("      (descriptor type 0x%02x, %d bytes)\n", type, len);
            break;
        }
        i += len;
    }
}

static void verbose(const char *bus, const char *addr) {
    if (!strings_text) return;
    char *copy = xstrdup(strings_text), *save, *line;
    for (line = strtok_r(copy, "\n", &save); line; line = strtok_r(0, "\n", &save)) {
        if (line[0] == '#') continue;
        char *c[5];
        if (split_cols(line, c, 5) < 5 || strcmp(c[0], bus) || strcmp(c[1], addr)) continue;
        unsigned char buf[4096];
        if (!strcmp(c[2], "device")) decode_device(bus, addr, buf, unhex(c[4], buf, sizeof buf));
        else if (!strcmp(c[2], "config")) decode_config(buf, unhex(c[4], buf, sizeof buf));
    }
    free(copy);
    printf("\n");
}

int main(int argc, char **argv) {
    int verb = 0, stats = 0, tree = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-v")) verb = 1;
        else if (!strcmp(argv[i], "-s")) stats = 1;
        else if (!strcmp(argv[i], "-t")) tree = 1;
        else { fprintf(stderr, "usage: lsusb [-v] [-t] [-s]\n"); return 2; }
    }
    char *text = kinfo_text(K36_KINFO_USB);
    if (!text) {
        if (errno == ENOSYS) errx(1, "needs kern36's k36_kinfo system call");
        if (errno == ENODATA) { printf("no USB controller (xHCI) found\n"); return 0; }
        err(1, "k36_kinfo");
    }
    if (verb) strings_text = kinfo_text(K36_KINFO_USB_DESC);
    char *save, *line;
    for (line = strtok_r(text, "\n", &save); line; line = strtok_r(0, "\n", &save)) {
        if (line[0] == '#') {
            if (stats && !strncmp(line, "# dma_pages", 11)) printf("%s\n", line + 2);
            continue;
        }
        if (stats) continue;
        char *c[9];
        if (split_cols(line, c, 9) < 9) continue;
        int bus = atoi(c[0]), addr = atoi(c[1]);
        if (addr == 0) {
            printf("Bus %03d Device 000: ID %s %s [PCI %s]\n", bus, c[4], c[8], c[7]);
            continue;
        }
        if (tree) {
            int depth = 0;
            for (const char *p = c[2]; *p; p++) if (*p == '.') depth++;
            printf("%*s|__ Port %s: Dev %d, %s, %s, %s-speed: %s\n", 4 * depth + 4, "", c[2], addr, c[6],
                   c[5], c[3], c[8]);
        } else {
            printf("Bus %03d Device %03d: ID %s %s (port %s, %s-speed, class %s, driver %s%s%s)\n", bus, addr,
                   c[4], strcmp(c[8], "-") ? c[8] : "", c[2], c[3], c[5], c[6],
                   strcmp(c[7], "-") ? ", serial " : "", strcmp(c[7], "-") ? c[7] : "");
        }
        if (verb) {
            char b[16];
            snprintf(b, sizeof b, "%d", addr);
            verbose(c[0], b);
        }
    }
    free(text);
    free(strings_text);
    return 0;
}
