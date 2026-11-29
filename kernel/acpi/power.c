/* Buttons, lid, and the machine power-off / reset through ACPICA.
 *
 * Power button (ACPI 6.5 4.8.2.2.1): either a FIXED feature (PWRBTN_STS/EN in the PM1
 * registers, delivered by ACPICA's SCI handler to our fixed-event handler, in interrupt
 * context) or a CONTROL-METHOD device PNP0C0C that the firmware Notify()s with 0x80 (our
 * notify handler runs on acpid). FADT flag PWR_BUTTON says which one. Either way kern36
 * does what /sbin/init already understands as "power off": SIGUSR2 to PID 1 (the busybox
 * convention, see user/sbin/init.c). init runs the shutdown entries, kills the processes,
 * syncs, unmounts and calls reboot(RB_POWER_OFF) -> machine_power_off -> acpi_power_off.
 *
 * Sleep button (fixed or PNP0C0E) and lid switch (PNP0C0D, _LID) are only logged: kern36
 * has no suspend. */
#include "acpi.h"
#include "acpi_internal.h"
#include <kernel/acpi.h>
#include <kernel/io.h>
#include <kernel/printk.h>
#include <kernel/proc.h>
#include <kernel/timer.h>

#define K36_SIGUSR2 12            /* Linux number; init.c: SIGUSR2 = power off */

static uint64_t last_press_ns;
static uint32_t presses;
uint32_t acpi_power_button_presses(void);
uint32_t acpi_power_button_presses(void) { return presses; }

/* Interrupt context or acpid: only signal_send (safe from interrupt handlers) and kprintf. */
static void power_button_pressed(const char *how) {
    uint64_t now = timer_ns();
    presses++;
    /* Debounce: a press within 1 s of the previous one is the same press. */
    if (last_press_ns && now - last_press_ns < 1000000000ULL) return;
    last_press_ns = now;
    int r = signal_send(1, K36_SIGUSR2);
    kprintf("acpi: power button (%s): %s\n", how,
            r == 0 ? "asking init (pid 1) to power off (SIGUSR2)" : "no init process yet, ignored");
}

static UINT32 fixed_power(void *ctx) {
    (void)ctx;
    power_button_pressed("fixed feature");
    return ACPI_INTERRUPT_HANDLED;
}

static UINT32 fixed_sleep(void *ctx) {
    (void)ctx;
    kprintf("acpi: sleep button pressed (fixed feature); kern36 has no suspend, ignored\n");
    return ACPI_INTERRUPT_HANDLED;
}

enum btn { BTN_POWER, BTN_SLEEP, BTN_LID };

static void lid_report(ACPI_HANDLE h, const char *why) {
    uint64_t v;
    char path[64];
    if (acpi_eval_int(h, "_LID", &v) == 0)
        kprintf("acpi: lid %s %s (%s)\n", acpi_path(h, path, sizeof path), v ? "open" : "closed", why);
}

static void button_notify(ACPI_HANDLE h, UINT32 value, void *ctx) {
    enum btn b = (enum btn)(uintptr_t)ctx;
    char path[64];
    acpi_path(h, path, sizeof path);
    acpi_dbg("acpi: notify %s 0x%x\n", path, value);
    if (b == BTN_LID) { if (value == 0x80) lid_report(h, "notify"); return; }
    if (value == 0x80) {
        if (b == BTN_POWER) power_button_pressed(path);
        else kprintf("acpi: sleep button %s pressed; kern36 has no suspend, ignored\n", path);
    } else if (value == 0x02) {
        kprintf("acpi: %s: wake notification\n", path);
    }
}

static ACPI_STATUS add_button(ACPI_HANDLE h, UINT32 level, void *ctx, void **ret) {
    (void)level; (void)ret;
    char path[64];
    ACPI_STATUS st = AcpiInstallNotifyHandler(h, ACPI_DEVICE_NOTIFY, button_notify, ctx);
    enum btn b = (enum btn)(uintptr_t)ctx;
    kprintf("acpi: %s %s%s\n", b == BTN_POWER ? "power button" : b == BTN_SLEEP ? "sleep button" : "lid switch",
            acpi_path(h, path, sizeof path), ACPI_SUCCESS(st) ? "" : " (cannot install notify handler)");
    if (b == BTN_LID) lid_report(h, "at boot");
    return AE_OK;
}

/* Every Notify() in the namespace, for acpi=debug (handlers on the root object see all). */
static void global_notify(ACPI_HANDLE h, UINT32 value, void *ctx) {
    (void)ctx;
    char path[64];
    if (acpi_debug) kprintf("acpi: notify %s 0x%x\n", acpi_path(h, path, sizeof path), value);
}

void acpi_power_init(void) {
    if (!(AcpiGbl_FADT.Flags & ACPI_FADT_POWER_BUTTON)) {
        ACPI_STATUS st = AcpiInstallFixedEventHandler(ACPI_EVENT_POWER_BUTTON, fixed_power, NULL);
        kprintf("acpi: power button: fixed feature%s\n", ACPI_SUCCESS(st) ? "" : " (handler FAILED)");
    }
    if (!(AcpiGbl_FADT.Flags & ACPI_FADT_SLEEP_BUTTON))
        AcpiInstallFixedEventHandler(ACPI_EVENT_SLEEP_BUTTON, fixed_sleep, NULL);
    AcpiGetDevices("PNP0C0C", add_button, (void *)(uintptr_t)BTN_POWER, NULL);
    AcpiGetDevices("PNP0C0E", add_button, (void *)(uintptr_t)BTN_SLEEP, NULL);
    AcpiGetDevices("PNP0C0D", add_button, (void *)(uintptr_t)BTN_LID, NULL);
    AcpiInstallNotifyHandler(ACPI_ROOT_OBJECT, ACPI_SYSTEM_NOTIFY | ACPI_DEVICE_NOTIFY, global_notify, NULL);
}

/* ---- power off and reset ------------------------------------------------------------- */

void acpi_power_off(void) {
    if (acpi_mode != ACPI_MODE_FULL) return;       /* caller falls back (DSDT pattern) */
    kprintf("acpi: entering S5 (soft off)\n");
    /* _PTS(5) and _SST, evaluated with interrupts on (AML may sleep or use the EC). */
    ACPI_STATUS st = AcpiEnterSleepStatePrep(ACPI_STATE_S5);
    if (ACPI_FAILURE(st)) { kprintf("acpi: _PTS/S5 preparation failed: %s\n", AcpiFormatException(st)); return; }
    irq_disable();                                  /* ACPICA requires it (hwsleep.c) */
    st = AcpiEnterSleepState(ACPI_STATE_S5);
    /* Still here: SLP_TYP|SLP_EN did not power the machine off within 2 s (AcpiOsEnterSleep
     * in osl.c bounds the wait). Interrupts stay off; the caller's fallback runs next. */
    kprintf("acpi: S5 through ACPICA did not power off%s%s; falling back\n",
            ACPI_FAILURE(st) ? ": " : "", ACPI_FAILURE(st) ? AcpiFormatException(st) : "");
}

void acpi_reset(void) {
    /* The FADT reset register (ACPI 6.5 4.8.4.6) needs no AML, but it is used only in full
     * mode: acpi=noaml must behave exactly like the kernel before ACPICA (machine_restart's
     * own 0xCF9 / 8042 chain). */
    if (acpi_mode != ACPI_MODE_FULL) return;
    if (!(AcpiGbl_FADT.Flags & ACPI_FADT_RESET_REGISTER) || !AcpiGbl_FADT.ResetRegister.Address) return;
    kprintf("acpi: reset through the FADT reset register (%s 0x%lx <- 0x%x)\n",
            AcpiGbl_FADT.ResetRegister.SpaceId == ACPI_ADR_SPACE_SYSTEM_IO ? "port" : "space",
            (unsigned long)AcpiGbl_FADT.ResetRegister.Address, AcpiGbl_FADT.ResetValue);
    ACPI_STATUS st = AcpiReset();
    timer_udelay(50000);
    kprintf("acpi: AcpiReset did not reset the machine (%s); falling back\n", AcpiFormatException(st));
}
