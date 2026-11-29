/* lsacpi - list the ACPI namespace devices the firmware describes.
 *
 *   lsacpi        devices with a hardware ID (_HID), and whether they are present
 *   lsacpi -a     every device, processor, thermal zone and power resource
 *   lsacpi -r     PCI interrupt routing: what the _PRT says for each PCI function
 *   lsacpi -i     interrupt lines (GSIs) the ACPI code programmed, with counts
 *
 * Data: k36_kinfo K36_KINFO_ACPI_DEVICES / _PCIIRQ / _IRQS (kernel/acpi/, docs/acpi.md).
 * STATUS is the device's _STA: bit 0 present, 1 enabled, 2 shown in UI, 3 functioning,
 * 4 battery present (ACPI 6.5 6.3.7); devices without _STA count as 0xf. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <err.h>
#include <unistd.h>
#include <k36_kinfo.h>
#include "util.h"

static char *get(int what) {
    char *t = kinfo_text(what);
    if (!t) {
        if (errno == ENOSYS) errx(1, "needs kern36's k36_kinfo system call");
        if (errno == ENODATA) errx(1, "ACPI is not available (booted with acpi=off or acpi=noaml, or the AML failed: see dmesg)");
        err(1, "k36_kinfo");
    }
    return t;
}

/* A few well-known IDs, to make the list readable (ACPI 6.5 5.6.7, PNP ID registry). */
static const char *describe(const char *hid) {
    static const struct { const char *id, *what; } t[] = {
        { "PNP0A03", "PCI root bridge" }, { "PNP0A08", "PCI Express root bridge" },
        { "PNP0C09", "embedded controller" }, { "PNP0C0A", "battery" }, { "ACPI0003", "AC adapter" },
        { "PNP0C0C", "power button" }, { "PNP0C0E", "sleep button" }, { "PNP0C0D", "lid switch" },
        { "PNP0C0F", "PCI interrupt link" }, { "PNP0103", "HPET" }, { "PNP0B00", "RTC" },
        { "PNP0303", "PS/2 keyboard" }, { "PNP0F13", "PS/2 mouse" }, { "PNP0501", "serial port" },
        { "PNP0400", "parallel port" }, { "PNP0700", "floppy controller" }, { "PNP0C01", "system board" },
        { "PNP0C02", "motherboard resources" }, { "PNP0000", "interrupt controller" },
        { "PNP0100", "timer" }, { "PNP0200", "DMA controller" }, { "PNP0800", "speaker" },
        { "PNP0C14", "WMI" }, { "ACPI0007", "processor" }, { "ACPI0010", "processor container" },
        { "PNP0C80", "memory device" }, { "ACPI0006", "GPE block" }, { "QEMU0002", "QEMU fw_cfg" },
        { "ACPI0013", "generic event device" }, { "PNP0A06", "generic container" },
        { "PNP0A05", "generic container" }, { "PNP0C0B", "fan" }, { "INT33A1", "Intel power engine" },
        { "PNP0C50", "I2C HID device" }, { "ACPI000E", "time and alarm device" },
    };
    for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++) if (!strcmp(t[i].id, hid)) return t[i].what;
    return "";
}

static void status_words(unsigned long sta, char *buf, size_t cap) {
    if (!(sta & 1)) { snprintf(buf, cap, "absent"); return; }
    snprintf(buf, cap, "present%s%s%s", sta & 2 ? ",enabled" : ",disabled", sta & 8 ? "" : ",FAILED",
             sta & 0x10 ? ",battery" : "");
}

static void devices(int all) {
    char *text = get(K36_KINFO_ACPI_DEVICES), *save, *line;
    int n = 0;
    for (line = strtok_r(text, "\n", &save); line; line = strtok_r(0, "\n", &save)) {
        char *c[6];
        if (line[0] == '#' || split_cols(line, c, 6) < 6) continue;
        /* PATH TYPE HID STATUS UID CIDS */
        if (!all && !strcmp(c[2], "-")) continue;
        unsigned long sta = strtoul(c[3], 0, 16);
        char st[48];
        status_words(sta, st, sizeof st);
        if (!strcmp(c[1], "power")) snprintf(st, sizeof st, "%s", sta & 1 ? "on" : "off");
        const char *d = describe(c[2]);
        if (!*d && strcmp(c[5], "-")) {
            char cid[24];
            snprintf(cid, sizeof cid, "%s", c[5]);
            char *comma = strchr(cid, ',');
            if (comma) *comma = 0;
            d = describe(cid);
        }
        printf("%-28s %-9s %-9s %-26s %s", c[0], c[1], c[2], st, d);
        if (strcmp(c[4], "-")) printf("%s[uid %s]", *d ? " " : "", c[4]);
        printf("\n");
        if (all && strcmp(c[5], "-")) printf("%-28s   compatible: %s\n", "", c[5]);
        n++;
    }
    printf("%d object(s)\n", n);
    free(text);
}

static void dump(int what) {
    char *text = get(what);
    fputs(text, stdout);
    free(text);
}

int main(int argc, char **argv) {
    int all = 0, routes = 0, irqs = 0, c;
    while ((c = getopt(argc, argv, "arih")) != -1) {
        switch (c) {
        case 'a': all = 1; break;
        case 'r': routes = 1; break;
        case 'i': irqs = 1; break;
        default:
            fprintf(stderr, "usage: lsacpi [-a] [-r] [-i]\n"
                            "  -a every namespace device  -r PCI interrupt routing  -i ACPI interrupt lines\n");
            return c == 'h' ? 0 : 2;
        }
    }
    if (routes) dump(K36_KINFO_ACPI_PCIIRQ);
    if (irqs) dump(K36_KINFO_ACPI_IRQS);
    if (!routes && !irqs) devices(all);
    return 0;
}
