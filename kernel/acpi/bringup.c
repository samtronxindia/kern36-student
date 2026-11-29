/* ACPI bring-up with ACPICA: acpi_late_init(), the kernel's single entry point into the
 * AML side of ACPI. The order follows the ACPICA Programmer Reference ("Subsystem
 * initialization sequence") and what Linux does (drivers/acpi/bus.c), see docs/acpi.md:
 *
 *   1. AcpiInitializeSubsystem        ACPICA globals, caches, the namespace root
 *   2. AcpiInitializeTables           RSDP -> XSDT -> table list (no AML yet)   [acpi=noaml stops here]
 *   3. AcpiLoadTables                 parse DSDT + SSDTs into the namespace
 *   4. EC from the ECDT               handler only (no _REG yet): early EC access for _INI
 *   5. AcpiEnableSubsystem            legacy -> ACPI mode (SMI_CMD), SCI handler, fixed events
 *   6. AcpiInitializeObjects          _INI and _STA of every device, _REG of default regions
 *   7. EC: _REG / PNP0C09 device      the EC's _REG(3,1); the DSDT EC if there was no ECDT
 *   8. \_PIC(1)                       "we use the IOAPIC": must precede every _PRT evaluation
 *   9. services                       buttons/lid, battery/AC/thermal, PCI _PRT routing
 *  10. AcpiUpdateAllGpes              enable runtime GPEs that have _Lxx/_Exx methods
 *
 * Steps 6-7 are in Linux's order (drivers/acpi/bus.c: acpi_initialize_objects, then
 * acpi_ec_dsdt_probe): an EC's _STA, and the flags its _REG sets, often depend on _INI
 * having run (\_SB._INI computes the OS version from _OSI on most laptops).
 *
 * Any failure in 3-5 logs the ACPICA status and the phase, and leaves the kernel in
 * "tables" mode: everything works as before ACPICA (static MADT/HPET/MCFG/FADT parsing in
 * acpi.c, the DSDT byte-pattern power-off), only the AML services are missing. */
#include "acpi.h"
#include "accommon.h"
#include "acpi_internal.h"
#include <kernel/acpi.h>
#include <kernel/printk.h>
#include <kernel/string.h>
#include <kernel/timer.h>

enum acpi_mode acpi_mode = ACPI_MODE_OFF;
int acpi_debug;
char acpi_test[32];
const struct boot_info *acpi_bootinfo;
static uint64_t boot_cost_ns;

int acpi_aml_available(void) { return acpi_mode == ACPI_MODE_FULL; }
uint64_t acpi_boot_cost_ns(void);
uint64_t acpi_boot_cost_ns(void) { return boot_cost_ns; }

/* ---- helpers -------------------------------------------------------------------------- */

int acpi_eval_int(void *handle, const char *path, uint64_t *out) {
    ACPI_OBJECT obj;
    ACPI_BUFFER buf = { sizeof obj, &obj };
    ACPI_STATUS st = AcpiEvaluateObjectTyped(handle, (ACPI_STRING)path, NULL, &buf, ACPI_TYPE_INTEGER);
    if (ACPI_FAILURE(st)) return -1;
    *out = obj.Integer.Value;
    return 0;
}

const char *acpi_path(void *handle, char *buf, size_t cap) {
    ACPI_BUFFER b = { cap, buf };
    if (!handle || ACPI_FAILURE(AcpiGetName(handle, ACPI_FULL_PATHNAME, &b))) strlcpy(buf, "?", cap);
    return buf;
}

const char *acpi_status_str(uint32_t status) { return AcpiFormatException(status); }

/* Command line: acpi=off | noaml | debug, comma-separated; acpitest=<name> for the tests. */
static int cmdline_get(const char *cl, const char *key, char *out, size_t cap) {
    size_t kl = strlen(key);
    for (const char *s = cl; s && *s;) {
        while (*s == ' ' || *s == '\t') s++;
        const char *tok = s;
        while (*s && *s != ' ' && *s != '\t' && *s != '\n' && *s != '\r') s++;
        if ((size_t)(s - tok) > kl && !strncmp(tok, key, kl) && tok[kl] == '=') {
            size_t n = (size_t)(s - tok) - kl - 1;
            if (n >= cap) n = cap - 1;
            memcpy(out, tok + kl + 1, n);
            out[n] = 0;
            return 1;
        }
    }
    return 0;
}

static int has_word(const char *list, const char *w) {
    size_t wl = strlen(w);
    for (const char *p = list; *p;) {
        const char *e = p;
        while (*e && *e != ',') e++;
        if ((size_t)(e - p) == wl && !strncmp(p, w, wl)) return 1;
        p = *e ? e + 1 : e;
    }
    return 0;
}

static int step(const char *what, ACPI_STATUS st) {
    if (ACPI_SUCCESS(st)) return 0;
    kprintf("acpi: %s failed: %s\n", what, AcpiFormatException(st));
    return -1;
}

static void fall_back(const char *why) {
    acpi_phase_end();
    acpi_mode = ACPI_MODE_TABLES;
    kprintf("acpi: %s: AML services disabled, continuing with the static ACPI tables only "
            "(power-off by DSDT pattern, no PCI interrupt routing, no battery/EC)\n", why);
}

/* ---- the sequence ----------------------------------------------------------------------- */

void acpi_late_init(const struct boot_info *bi) {
    static int done;
    if (done) return;
    done = 1;
    acpi_bootinfo = bi;
    const char *cl = bi && bi->cmdline ? bi->cmdline : "";
    char opt[64] = "";
    cmdline_get(cl, "acpi", opt, sizeof opt);
    cmdline_get(cl, "acpitest", acpi_test, sizeof acpi_test);
    acpi_debug = has_word(opt, "debug");
    if (has_word(opt, "off")) {
        kprintf("acpi: acpi=off: no AML interpreter, static tables only\n");
        return;
    }
    if (!acpi_rsdp_phys()) { kprintf("acpi: no RSDP, ACPICA not started\n"); return; }

    uint64_t t0 = timer_ns();
    acpi_osl_early_init();
    if (acpi_debug) {
#ifdef ACPI_DEBUG_OUTPUT
        AcpiDbgLevel = ACPI_LV_INIT | ACPI_LV_INFO | ACPI_LV_REPAIR | ACPI_LV_INIT_NAMES;
        AcpiDbgLayer = ACPI_ALL_COMPONENTS;
#endif
        AcpiGbl_EnableAmlDebugObject = TRUE;   /* Store(x, Debug) in AML -> kernel log */
    }
    kprintf("acpi: ACPICA %x (third_party/acpica, BSD-3-Clause), mode %s%s\n", ACPI_CA_VERSION,
            has_word(opt, "noaml") ? "tables only (acpi=noaml)" : "full",
            acpi_debug ? ", debug" : "");

    acpi_phase_begin("AcpiInitializeSubsystem");
    if (step("AcpiInitializeSubsystem", AcpiInitializeSubsystem())) { acpi_phase_end(); return; }
    acpi_phase_begin("AcpiInitializeTables");
    /* NULL: ACPICA allocates the root table array (so it can grow if SSDTs are loaded). */
    if (step("AcpiInitializeTables", AcpiInitializeTables(NULL, 32, FALSE))) { acpi_phase_end(); return; }
    acpi_mode = ACPI_MODE_TABLES;
    acpi_phase_end();
    if (has_word(opt, "noaml")) {
        kprintf("acpi: acpi=noaml: tables only, namespace not loaded\n");
        boot_cost_ns = timer_ns() - t0;
        return;
    }

    acpi_phase_begin("AcpiLoadTables (DSDT + SSDTs)");
    if (step("AcpiLoadTables", AcpiLoadTables())) { fall_back("cannot load the namespace"); return; }
    acpi_phase_begin("EC from the ECDT");
    acpi_ec_early_init();
    acpi_phase_begin("AcpiEnableSubsystem (ACPI mode, SCI)");
    if (step("AcpiEnableSubsystem", AcpiEnableSubsystem(ACPI_FULL_INITIALIZATION))) {
        fall_back("cannot enter ACPI mode");
        return;
    }
    if (acpi_testing("amlfail")) {        /* test of the fallback state (run_acpi_tests.py) */
        fall_back("acpitest=amlfail");
        return;
    }
    acpi_phase_begin("AcpiInitializeObjects (_INI, _STA, _REG)");
    /* A failure here is usually one broken _INI; the namespace is usable, keep going. */
    step("AcpiInitializeObjects", AcpiInitializeObjects(ACPI_FULL_INITIALIZATION));
    acpi_phase_begin("embedded controller (_REG, _GPE)");
    acpi_ec_init();

    /* \_PIC(1): APIC interrupt model (ACPI 6.5 5.8.1). Firmware switches its _PRT to
     * GSIs/APIC links; optional, so AE_NOT_FOUND is fine. */
    acpi_phase_begin("\\_PIC(1)");
    ACPI_OBJECT arg = { .Integer = { ACPI_TYPE_INTEGER, 1 } };
    ACPI_OBJECT_LIST args = { 1, &arg };
    ACPI_STATUS st = AcpiEvaluateObject(NULL, "\\_PIC", &args, NULL);
    if (ACPI_FAILURE(st) && st != AE_NOT_FOUND) kprintf("acpi: \\_PIC(1): %s\n", AcpiFormatException(st));
    acpi_mode = ACPI_MODE_FULL;

    acpi_phase_begin("buttons and lid");
    acpi_power_init();
    acpi_phase_begin("battery, AC adapter, thermal zones");
    acpi_battery_init();
    acpi_phase_begin("PCI interrupt routing (_PRT)");
    acpi_pci_irq_init();
    acpi_phase_begin("AcpiUpdateAllGpes");
    step("AcpiUpdateAllGpes", AcpiUpdateAllGpes());
    acpi_phase_begin("deferred events (boot)");
    acpi_worker_drain();
    acpi_phase_end();

    boot_cost_ns = timer_ns() - t0;
    uint32_t ntables = AcpiGbl_RootTableList.CurrentTableCount;
    kprintf("acpi: ready in %lu ms: %u tables, SCI IRQ %u, %s\n",
            boot_cost_ns / 1000000, ntables, (unsigned)AcpiGbl_FADT.SciInterrupt, AcpiGbl_ReducedHardware ? "hardware-reduced" : "full hardware");
    if (acpi_testing("irq") || acpi_testing("storm")) acpi_irqtest_start(acpi_test);
}
