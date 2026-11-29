/* Control-method batteries (PNP0C0A, ACPI 6.5 10.2), AC adapters (ACPI0003, 10.3) and
 * thermal zones (chapter 11, read-only: _TMP, _CRT, _PSV). Everything is evaluated in
 * process context: on k36_kinfo reads (fresh values for the `acpi` program) and in the
 * notify handlers, which ACPICA runs on acpid. Nothing here runs in interrupt context.
 *
 * Battery methods:
 *   _STA  bit 4 = battery present
 *   _BIX  (ACPI 4.0+) / _BIF (1.0): static information, re-read on Notify(0x81)
 *   _BST  state (bit 0 discharging, bit 1 charging, bit 2 critical), present rate,
 *         remaining capacity, present voltage; re-read on Notify(0x80) and on every read
 *   units: _BIF/_BIX "power unit" 0 = mW/mWh, 1 = mA/mAh; 0xFFFFFFFF = unknown
 * AC adapter: _PSR 1 = on-line. Notify(0x80) = status changed.
 * Thermal zone: _TMP in tenths of a kelvin. Notify(0x80) = temperature changed, 0x81 =
 * trip points changed. kern36 does no active/passive cooling: the firmware's own
 * protection (and the EC's fan control) stays in charge. */
#include "acpi.h"
#include "acpi_internal.h"
#include <kernel/printk.h>
#include <kernel/string.h>

#define MAX_BAT 4
#define MAX_AC 2
#define MAX_TZ 8
#define UNKNOWN 0xFFFFFFFFu

struct battery {
    ACPI_HANDLE h;
    char name[5];
    int present;
    /* static information */
    uint32_t unit, design, full, technology, voltage_design, cycles;
    char model[32], serial[24], type[16], oem[24];
    /* status */
    uint32_t state, rate, remaining, voltage;
};
struct adapter { ACPI_HANDLE h; char name[5]; int online; };
struct tzone { ACPI_HANDLE h; char name[5]; int32_t temp_dk, crit_dk, psv_dk; };

static uint32_t bat_notifies, ac_notifies, tz_notifies;
static struct battery bats[MAX_BAT];
static struct adapter acs[MAX_AC];
static struct tzone tzs[MAX_TZ];
static int nbats, nacs, ntzs;

static void short_name(ACPI_HANDLE h, char out[5]) {
    char buf[8];
    ACPI_BUFFER b = { sizeof buf, buf };
    if (ACPI_FAILURE(AcpiGetName(h, ACPI_SINGLE_NAME, &b))) strlcpy(buf, "????", sizeof buf);
    memcpy(out, buf, 4);
    out[4] = 0;
    for (int i = 3; i > 0 && out[i] == '_'; i--) out[i] = 0;   /* "TZ0_" -> "TZ0" */
}

static uint32_t pkg_int(ACPI_OBJECT *p, uint32_t i) {
    if (i >= p->Package.Count || p->Package.Elements[i].Type != ACPI_TYPE_INTEGER) return UNKNOWN;
    return (uint32_t)p->Package.Elements[i].Integer.Value;
}

static void pkg_str(ACPI_OBJECT *p, uint32_t i, char *out, size_t cap) {
    out[0] = 0;
    if (i >= p->Package.Count) return;
    ACPI_OBJECT *e = &p->Package.Elements[i];
    if (e->Type == ACPI_TYPE_STRING) {
        size_t n = 0;
        for (uint32_t k = 0; k < e->String.Length && e->String.Pointer[k] && n + 1 < cap; k++) {
            char c = e->String.Pointer[k];
            out[n++] = (c == ' ' || c < 0x20 || c > 0x7e) ? '_' : c;   /* kinfo: no spaces */
        }
        out[n] = 0;
        while (n && out[n - 1] == '_') out[--n] = 0;
    } else if (e->Type == ACPI_TYPE_BUFFER) {
        size_t n = 0;
        for (uint32_t k = 0; k < e->Buffer.Length && e->Buffer.Pointer[k] && n + 1 < cap; k++)
            out[n++] = (e->Buffer.Pointer[k] >= 0x21 && e->Buffer.Pointer[k] <= 0x7e) ? (char)e->Buffer.Pointer[k] : '_';
        out[n] = 0;
    }
    if (!out[0]) strlcpy(out, "-", cap);
}

/* Evaluate a method returning a package. Caller frees buf.Pointer with AcpiOsFree. */
static ACPI_OBJECT *eval_pkg(ACPI_HANDLE h, const char *m, ACPI_BUFFER *buf) {
    buf->Length = ACPI_ALLOCATE_BUFFER;
    buf->Pointer = NULL;
    if (ACPI_FAILURE(AcpiEvaluateObjectTyped(h, (ACPI_STRING)m, NULL, buf, ACPI_TYPE_PACKAGE))) return NULL;
    return buf->Pointer;
}

/* bat_info/bat_status/ac_status/tz_read evaluate AML, which may sleep (AML Sleep(), a
 * mutex, the EC), so another process (or acpid) can read the same entry meanwhile: they
 * work on a private copy and store the result in one go, never leaving half-updated
 * fields ("unknown") visible. */
static void bat_info(struct battery *dst) {
    struct battery copy = *dst, *b = &copy;
    uint64_t sta;
    b->present = acpi_eval_int(b->h, "_STA", &sta) != 0 || (sta & 0x10);
    if (!b->present) { dst->present = 0; return; }
    ACPI_BUFFER buf;
    ACPI_OBJECT *p = eval_pkg(b->h, "_BIX", &buf);
    if (p && p->Package.Count >= 20) {
        b->unit = pkg_int(p, 1); b->design = pkg_int(p, 2); b->full = pkg_int(p, 3);
        b->technology = pkg_int(p, 4); b->voltage_design = pkg_int(p, 5); b->cycles = pkg_int(p, 8);
        pkg_str(p, 16, b->model, sizeof b->model); pkg_str(p, 17, b->serial, sizeof b->serial);
        pkg_str(p, 18, b->type, sizeof b->type); pkg_str(p, 19, b->oem, sizeof b->oem);
    } else {
        if (p) AcpiOsFree(buf.Pointer);
        p = eval_pkg(b->h, "_BIF", &buf);
        if (!p || p->Package.Count < 13) {
            char path[64];
            kprintf("acpi: battery %s: no usable _BIX/_BIF\n", acpi_path(b->h, path, sizeof path));
            if (p) AcpiOsFree(buf.Pointer);
            *dst = copy;
            return;
        }
        b->unit = pkg_int(p, 0); b->design = pkg_int(p, 1); b->full = pkg_int(p, 2);
        b->technology = pkg_int(p, 3); b->voltage_design = pkg_int(p, 4); b->cycles = UNKNOWN;
        pkg_str(p, 9, b->model, sizeof b->model); pkg_str(p, 10, b->serial, sizeof b->serial);
        pkg_str(p, 11, b->type, sizeof b->type); pkg_str(p, 12, b->oem, sizeof b->oem);
    }
    AcpiOsFree(buf.Pointer);
    /* Only the static fields: a concurrent bat_status may have stored newer status. */
    dst->present = b->present;
    dst->unit = b->unit; dst->design = b->design; dst->full = b->full;
    dst->technology = b->technology; dst->voltage_design = b->voltage_design; dst->cycles = b->cycles;
    memcpy(dst->model, b->model, sizeof b->model); memcpy(dst->serial, b->serial, sizeof b->serial);
    memcpy(dst->type, b->type, sizeof b->type); memcpy(dst->oem, b->oem, sizeof b->oem);
}

static void bat_status(struct battery *b) {
    uint64_t sta;
    int present = acpi_eval_int(b->h, "_STA", &sta) != 0 || (sta & 0x10);
    uint32_t state = UNKNOWN, rate = UNKNOWN, remaining = UNKNOWN, voltage = UNKNOWN;
    if (present) {
        ACPI_BUFFER buf;
        ACPI_OBJECT *p = eval_pkg(b->h, "_BST", &buf);
        if (p) {
            if (p->Package.Count >= 4) {
                state = pkg_int(p, 0); rate = pkg_int(p, 1);
                remaining = pkg_int(p, 2); voltage = pkg_int(p, 3);
            }
            AcpiOsFree(buf.Pointer);
        }
    }
    b->present = present;
    b->state = state; b->rate = rate; b->remaining = remaining; b->voltage = voltage;
}

static const char *bat_state(const struct battery *b) {
    if (!b->present) return "absent";
    if (b->state == UNKNOWN) return "unknown";
    if (b->state & 2) return "charging";
    if (b->state & 1) return "discharging";
    return (b->full != UNKNOWN && b->remaining != UNKNOWN && b->remaining >= b->full) ? "full" : "idle";
}

static int bat_percent(const struct battery *b) {
    uint32_t full = (b->full != UNKNOWN && b->full) ? b->full : b->design;
    if (!b->present || full == UNKNOWN || !full || b->remaining == UNKNOWN) return -1;
    uint64_t pct = (uint64_t)b->remaining * 100 / full;
    return pct > 100 ? 100 : (int)pct;
}

static void ac_status(struct adapter *a) {
    uint64_t v;
    int online = acpi_eval_int(a->h, "_PSR", &v) == 0 ? (int)v : -1;
    a->online = online;
}

static void tz_read(struct tzone *z) {
    uint64_t v;
    int32_t t = acpi_eval_int(z->h, "_TMP", &v) == 0 ? (int32_t)v : -1;
    int32_t c = acpi_eval_int(z->h, "_CRT", &v) == 0 ? (int32_t)v : -1;
    int32_t p = acpi_eval_int(z->h, "_PSV", &v) == 0 ? (int32_t)v : -1;
    z->temp_dk = t; z->crit_dk = c; z->psv_dk = p;
}

/* Tenths of a kelvin -> tenths of a degree Celsius (callers check dk < 0: "unknown"). */
static int dk_to_dc(int32_t dk) { return dk - 2732; }

/* "36.9", "-5.3" or "-" (unknown) */
static void fmt_dc(char *buf, size_t cap, int32_t dk) {
    if (dk < 0) { strlcpy(buf, "-", cap); return; }
    int dc = dk_to_dc(dk), a = dc < 0 ? -dc : dc;
    ksnprintf(buf, cap, "%s%d.%d", dc < 0 ? "-" : "", a / 10, a % 10);
}

static void log_battery(struct battery *b, const char *why) {
    int pct = bat_percent(b);
    if (pct < 0) kprintf("acpi: battery %s (%s): %s, %s\n", b->name, why, b->present ? "present" : "absent", bat_state(b));
    else kprintf("acpi: battery %s (%s): %s, %s, %d%%\n", b->name, why, b->present ? "present" : "absent",
                 bat_state(b), pct);
}

/* ---- notifications (acpid) -------------------------------------------------------------- */

static void bat_notify(ACPI_HANDLE h, UINT32 value, void *ctx) {
    (void)h;
    struct battery *b = ctx;
    bat_notifies++;
    if (value == 0x81) bat_info(b);          /* information changed (e.g. battery swapped) */
    if (value == 0x80 || value == 0x81) {
        bat_status(b);
        /* Some firmware sends 0x80 for every percent; log those only with acpi=debug. */
        if (value == 0x81 || acpi_debug) log_battery(b, value == 0x80 ? "status change" : "info change");
    } else acpi_dbg("acpi: battery %s notify 0x%x\n", b->name, value);
}

static void ac_notify(ACPI_HANDLE h, UINT32 value, void *ctx) {
    (void)h;
    struct adapter *a = ctx;
    ac_notifies++;
    if (value != 0x80) return;
    int before = a->online;
    ac_status(a);
    kprintf("acpi: AC adapter %s %s%s\n", a->name, a->online == 1 ? "on-line" : a->online == 0 ? "off-line" : "unknown",
            before == a->online ? " (no change)" : "");
    /* Batteries often do not notify themselves when the adapter changes (Linux re-reads
     * them too). */
    for (int i = 0; i < nbats; i++) bat_status(&bats[i]);
}

static void tz_notify(ACPI_HANDLE h, UINT32 value, void *ctx) {
    (void)h;
    struct tzone *z = ctx;
    tz_notifies++;
    tz_read(z);
    if (value == 0x81 || (value == 0x80 && acpi_debug)) {   /* 0x80 can come every few seconds */
        char t[16];
        fmt_dc(t, sizeof t, z->temp_dk);
        kprintf("acpi: thermal zone %s: %s C%s\n", z->name, t, value == 0x81 ? " (trip points changed)" : "");
    }
}

/* ---- discovery ------------------------------------------------------------------------------ */

static ACPI_STATUS bat_cb(ACPI_HANDLE h, UINT32 l, void *c, void **r) {
    (void)l; (void)c; (void)r;
    if (nbats >= MAX_BAT) return AE_OK;
    struct battery *b = &bats[nbats++];
    memset(b, 0, sizeof *b);
    b->h = h;
    short_name(h, b->name);
    bat_info(b);
    bat_status(b);
    AcpiInstallNotifyHandler(h, ACPI_DEVICE_NOTIFY, bat_notify, b);
    char path[64];
    int pct = bat_percent(b);
    kprintf("acpi: battery %s: %s %s, %s, %d%%, design %u %s, model %s\n", acpi_path(h, path, sizeof path),
            b->present ? "present" : "absent", b->technology == 1 ? "rechargeable" : "primary",
            bat_state(b), pct, b->design, b->unit == 1 ? "mAh" : "mWh", b->model[0] ? b->model : "-");
    return AE_OK;
}

static ACPI_STATUS ac_cb(ACPI_HANDLE h, UINT32 l, void *c, void **r) {
    (void)l; (void)c; (void)r;
    if (nacs >= MAX_AC) return AE_OK;
    struct adapter *a = &acs[nacs++];
    a->h = h;
    short_name(h, a->name);
    ac_status(a);
    AcpiInstallNotifyHandler(h, ACPI_DEVICE_NOTIFY, ac_notify, a);
    char path[64];
    kprintf("acpi: AC adapter %s: %s\n", acpi_path(h, path, sizeof path),
            a->online == 1 ? "on-line" : a->online == 0 ? "off-line" : "unknown");
    return AE_OK;
}

static ACPI_STATUS tz_cb(ACPI_HANDLE h, UINT32 l, void *c, void **r) {
    (void)l; (void)c; (void)r;
    if (ntzs >= MAX_TZ) return AE_OK;
    struct tzone *z = &tzs[ntzs++];
    z->h = h;
    short_name(h, z->name);
    tz_read(z);
    AcpiInstallNotifyHandler(h, ACPI_DEVICE_NOTIFY, tz_notify, z);
    char path[64], tmp[16], crit[16];
    fmt_dc(tmp, sizeof tmp, z->temp_dk);
    fmt_dc(crit, sizeof crit, z->crit_dk);
    kprintf("acpi: thermal zone %s: %s C, critical %s C\n", acpi_path(h, path, sizeof path), tmp, crit);
    return AE_OK;
}

void acpi_battery_init(void) {
    AcpiGetDevices("PNP0C0A", bat_cb, NULL, NULL);
    AcpiGetDevices("ACPI0003", ac_cb, NULL, NULL);
    AcpiWalkNamespace(ACPI_TYPE_THERMAL, ACPI_ROOT_OBJECT, ACPI_UINT32_MAX, tz_cb, NULL, NULL, NULL);
}

/* ---- k36_kinfo ---------------------------------------------------------------------------------- */

static void num(char *buf, size_t cap, uint32_t v) {
    if (v == UNKNOWN) strlcpy(buf, "-", cap);
    else ksnprintf(buf, cap, "%u", v);
}

void acpi_battery_report(struct acpi_text *t) {
    acpi_tprintf(t, "# NAME TYPE PRESENT STATE PERCENT RATE REMAINING FULL DESIGN VOLTAGE UNIT TECHNOLOGY CYCLES DESCRIPTION\n");
    for (int i = 0; i < nacs; i++) {
        ac_status(&acs[i]);
        acpi_tprintf(t, "%s ac 1 %s - - - - - - - - - -\n", acs[i].name,
                     acs[i].online == 1 ? "online" : acs[i].online == 0 ? "offline" : "unknown");
    }
    for (int i = 0; i < nbats; i++) {
        struct battery *b = &bats[i];
        bat_status(b);
        char rate[12], rem[12], full[12], des[12], volt[12], cyc[12];
        num(rate, sizeof rate, b->rate); num(rem, sizeof rem, b->remaining); num(full, sizeof full, b->full);
        num(des, sizeof des, b->design); num(volt, sizeof volt, b->voltage); num(cyc, sizeof cyc, b->cycles);
        int pct = bat_percent(b);
        char ps[8];
        if (pct < 0) strlcpy(ps, "-", sizeof ps); else ksnprintf(ps, sizeof ps, "%d", pct);
        acpi_tprintf(t, "%s battery %d %s %s %s %s %s %s %s %s %s %s %s %s %s\n", b->name, b->present,
                     bat_state(b), ps, rate, rem, full, des, volt, b->unit == 1 ? "mA" : "mW",
                     b->technology == 1 ? "rechargeable" : "primary", cyc,
                     b->model[0] ? b->model : "-", b->type[0] ? b->type : "-", b->oem[0] ? b->oem : "-");
    }
}

void acpi_notify_report(struct acpi_text *t) {
    acpi_tprintf(t, "batteries %d\nac_adapters %d\nthermal_zones %d\nbattery_notifies %u\nac_notifies %u\n"
                 "thermal_notifies %u\n", nbats, nacs, ntzs, bat_notifies, ac_notifies, tz_notifies);
}

void acpi_thermal_report(struct acpi_text *t) {
    acpi_tprintf(t, "# NAME TEMP_DC CRITICAL_DC PASSIVE_DC PATH\n");
    for (int i = 0; i < ntzs; i++) {
        struct tzone *z = &tzs[i];
        tz_read(z);
        char path[64], a[12], c[12], p[12];
        if (z->temp_dk < 0) strlcpy(a, "-", sizeof a); else ksnprintf(a, sizeof a, "%d", dk_to_dc(z->temp_dk));
        if (z->crit_dk < 0) strlcpy(c, "-", sizeof c); else ksnprintf(c, sizeof c, "%d", dk_to_dc(z->crit_dk));
        if (z->psv_dk < 0) strlcpy(p, "-", sizeof p); else ksnprintf(p, sizeof p, "%d", dk_to_dc(z->psv_dk));
        acpi_tprintf(t, "%s %s %s %s %s\n", z->name, a, c, p, acpi_path(z->h, path, sizeof path));
    }
}
