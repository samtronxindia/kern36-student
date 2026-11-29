/* acpi - battery, AC adapter and thermal information, like the Linux `acpi` tool.
 *
 *   acpi            batteries
 *   acpi -a         AC adapters          acpi -t   thermal zones
 *   acpi -i         battery details (and thermal trip points with -t)
 *   acpi -V         everything (-b -a -t -i)
 *   acpi -s         ACPI status (interpreter mode, event counters, EC)
 *
 * Data: k36_kinfo K36_KINFO_ACPI_POWER / _THERMAL / _STATUS (kernel/acpi/, docs/acpi.md).
 * The kernel evaluates _BST, _PSR and _TMP when we ask, so values are current. */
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

static long num(const char *s) { return strcmp(s, "-") ? strtol(s, 0, 10) : -1; }

static void cap_word(char *s) { if (s[0] >= 'a' && s[0] <= 'z') s[0] -= 32; }

static void batteries(int info) {
    char *text = get(K36_KINFO_ACPI_POWER), *save, *line;
    int n = 0;
    for (line = strtok_r(text, "\n", &save); line; line = strtok_r(0, "\n", &save)) {
        char *c[14];
        if (line[0] == '#' || split_cols(line, c, 14) < 14 || strcmp(c[1], "battery")) continue;
        /* NAME TYPE PRESENT STATE PERCENT RATE REMAINING FULL DESIGN VOLTAGE UNIT TECHNOLOGY CYCLES DESCRIPTION */
        char state[16];
        snprintf(state, sizeof state, "%s", c[3]);
        cap_word(state);
        if (!strcmp(c[2], "0")) { printf("Battery %d: not present\n", n++); continue; }
        long pct = num(c[4]), rate = num(c[5]), rem = num(c[6]), full = num(c[7]), design = num(c[8]);
        printf("Battery %d: %s, %ld%%", n, state, pct < 0 ? 0 : pct);
        if (rate > 0 && rem >= 0 && !strcmp(c[3], "discharging")) {
            long secs = rem * 3600 / rate;
            printf(", %02ld:%02ld:%02ld remaining", secs / 3600, secs / 60 % 60, secs % 60);
        } else if (rate > 0 && rem >= 0 && full > rem && !strcmp(c[3], "charging")) {
            long secs = (full - rem) * 3600 / rate;
            printf(", %02ld:%02ld:%02ld until charged", secs / 3600, secs / 60 % 60, secs % 60);
        } else if (!strcmp(c[3], "charging") && rate <= 0) {
            printf(", charging at zero rate - will never fully charge.");
        }
        printf("\n");
        if (info) {
            const char *u = !strcmp(c[10], "mA") ? "mAh" : "mWh";
            printf("Battery %d: design capacity %ld %s, last full capacity %ld %s", n, design, u, full, u);
            if (design > 0 && full >= 0) printf(" = %ld%%", full * 100 / design);
            printf("\nBattery %d: %s, voltage %s mV, cycles %s, %s\n", n, c[11], c[9], c[12], c[13]);
        }
        n++;
    }
    if (!n) printf("No support for device type: power_supply\n");
    free(text);
}

static void adapters(void) {
    char *text = get(K36_KINFO_ACPI_POWER), *save, *line;
    int n = 0;
    for (line = strtok_r(text, "\n", &save); line; line = strtok_r(0, "\n", &save)) {
        char *c[14];
        if (line[0] == '#' || split_cols(line, c, 14) < 4 || strcmp(c[1], "ac")) continue;
        printf("Adapter %d: %s\n", n++, !strcmp(c[3], "online") ? "on-line" : !strcmp(c[3], "offline") ? "off-line" : "unknown");
    }
    if (!n) printf("No support for device type: power_supply (AC adapter)\n");
    free(text);
}

static void thermal(int trips) {
    char *text = get(K36_KINFO_ACPI_THERMAL), *save, *line;
    int n = 0;
    for (line = strtok_r(text, "\n", &save); line; line = strtok_r(0, "\n", &save)) {
        char *c[5];
        if (line[0] == '#' || split_cols(line, c, 5) < 5) continue;
        long t = num(c[1]), crit = num(c[2]);
        if (!strcmp(c[1], "-")) { printf("Thermal %d: unavailable\n", n++); continue; }
        long at = t < 0 ? -t : t;
        printf("Thermal %d: %s, %s%ld.%ld degrees C", n, strcmp(c[2], "-") && t >= crit ? "critical" : "ok",
               t < 0 ? "-" : "", at / 10, at % 10);
        if (strcmp(c[2], "-")) printf(" (critical %ld.%ld)", crit / 10, (crit < 0 ? -crit : crit) % 10);
        printf("\n");
        if (trips) {        /* like Linux acpi -V */
            int k = 0;
            for (int j = 2; j <= 3; j++) {
                if (!strcmp(c[j], "-")) continue;
                long v = num(c[j]), av = v < 0 ? -v : v;
                printf("Thermal %d: trip point %d switches to mode %s at temperature %s%ld.%ld degrees C\n",
                       n, k++, j == 2 ? "critical" : "passive", v < 0 ? "-" : "", av / 10, av % 10);
            }
        }
        n++;
    }
    if (!n) printf("No support for device type: thermal\n");
    free(text);
}

static void status(void) {
    char *text = get(K36_KINFO_ACPI_STATUS);
    fputs(text, stdout);
    free(text);
}

int main(int argc, char **argv) {
    int b = 0, a = 0, t = 0, i = 0, s = 0, c;
    while ((c = getopt(argc, argv, "batiVsh")) != -1) {
        switch (c) {
        case 'b': b = 1; break;
        case 'a': a = 1; break;
        case 't': t = 1; break;
        case 'i': i = b = 1; break;
        case 'V': b = a = t = i = 1; break;
        case 's': s = 1; break;
        default:
            fprintf(stderr, "usage: acpi [-b] [-a] [-t] [-i] [-V] [-s]\n"
                            "  -b batteries (default)  -a AC adapters  -t thermal zones\n"
                            "  -i battery details      -V everything   -s ACPI status\n");
            return c == 'h' ? 0 : 2;
        }
    }
    if (!b && !a && !t && !s) b = 1;
    if (s) status();
    if (b) batteries(i);
    if (a) adapters();
    if (t) thermal(i);
    return 0;
}
