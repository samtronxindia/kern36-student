/* Private interfaces between the files of kernel/acpi/ (the ACPICA glue). Not for other
 * subsystems: they use <kernel/acpi.h> and <kernel/acpi_irq.h>. Include after "acpi.h"
 * (ACPICA's header) when ACPICA types are needed. See docs/acpi.md. */
#ifndef KERNEL_ACPI_INTERNAL_H
#define KERNEL_ACPI_INTERNAL_H
#include <stddef.h>
#include <stdint.h>
#include <bootinfo.h>
#include <kernel/irq.h>
#include <kernel/string.h>

/* ---- state (bringup.c) ------------------------------------------------------------- */
enum acpi_mode {
    ACPI_MODE_OFF,      /* acpi=off: static tables only (kernel/acpi/acpi.c), no ACPICA */
    ACPI_MODE_TABLES,   /* acpi=noaml, or AML bring-up failed: ACPICA table manager only */
    ACPI_MODE_FULL,     /* namespace loaded, ACPI mode enabled, events running */
};
extern enum acpi_mode acpi_mode;
extern int acpi_debug;                    /* acpi=debug: verbose kern36-side logging */
/* acpitest=<name> (kernel/tests/acpi/run_acpi_tests.py): "" when not testing. Names:
 * irq, storm (irqtest.c), ec, ecpower (ec.c: simulated EC), s5fail (osl.c), amlfail
 * (bringup.c: fall back to tables mode after ACPI mode was entered). */
extern char acpi_test[32];
#define acpi_testing(name) (acpi_test[0] && !strcmp(acpi_test, (name)))
extern const struct boot_info *acpi_bootinfo;
uint64_t acpi_rsdp_phys(void);            /* acpi.c: the RSDP the bootloader gave us */

#define acpi_dbg(...) do { if (acpi_debug) kprintf(__VA_ARGS__); } while (0)

/* Bring-up watchdog: names what is running so a hang in AML can be reported (by a tick
 * hook, every few seconds) together with the AML method being executed. */
void acpi_phase_begin(const char *what);
void acpi_phase_end(void);
const char *acpi_phase_name(void);
/* The AML method ACPICA is executing right now, for log lines ("-" if none). */
const char *acpi_current_method(char *buf, size_t cap);

/* ---- OS services layer (osl.c) ----------------------------------------------------- */
void acpi_osl_early_init(void);           /* tick hook, mapping cache */
/* Deferred work (AcpiOsExecute's queue). Runs on the "acpid" kernel thread once the
 * scheduler is running; before that it is run by acpi_worker_drain() at the end of each
 * bring-up phase. */
int acpi_defer(void (*fn)(void *), void *ctx);
void acpi_worker_drain(void);
int acpi_worker_pid(void);
uint64_t acpi_defer_count(void);
/* Interrupt dispatch on a GSI shared by several handlers (osl.c owns the IOAPIC lines). */
typedef int (*acpi_gsi_fn)(void *ctx);   /* returns 1 if the interrupt was its device's */
int acpi_gsi_add(uint32_t gsi, int level, int active_low, acpi_gsi_fn fn, irq_handler_t h,
                 void *ctx, const char *who);
int acpi_gsi_remove(uint32_t gsi, acpi_gsi_fn fn, irq_handler_t h, void *ctx);
/* ISA IRQ -> GSI + flags from the MADT interrupt source overrides. dflt_level/dflt_low
 * are used when no override exists (ISA: edge/high; the SCI: level/low, ACPI 5.2.12.5). */
uint32_t acpi_isa_to_gsi(uint8_t irq, int dflt_level, int dflt_low, int *level, int *low);
/* For k36_kinfo: one line per GSI in use. */
struct acpi_text;
void acpi_gsi_report(struct acpi_text *t);

/* Simple growable text buffer for the k36_kinfo formats (kinfo.c). */
struct acpi_text { char *buf; size_t len, cap; int oom; };
void acpi_tprintf(struct acpi_text *t, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/* ---- services ---------------------------------------------------------------------- */
void acpi_pci_irq_init(void);             /* pci_irq.c: root bridges, _PRT, link devices */
void acpi_pci_irq_report(struct acpi_text *t);
void acpi_power_init(void);               /* power.c: buttons, lid, notify plumbing */
int  acpi_ec_early_init(void);            /* ec.c: ECDT (handler only, before _INI) */
void acpi_ec_init(void);                  /* ec.c: after _INI: _REG, PNP0C09 from the DSDT, _GPE */
void acpi_ec_test_tick(void);             /* ec.c: acpitest=ec|ecpower event injection (tick hook) */
void acpi_ec_report(struct acpi_text *t);
void acpi_battery_init(void);             /* battery.c: PNP0C0A, ACPI0003, thermal zones */
void acpi_battery_report(struct acpi_text *t);
void acpi_thermal_report(struct acpi_text *t);
void acpi_notify_report(struct acpi_text *t);   /* battery.c: device counts, notifications */
void acpi_devices_report(struct acpi_text *t);   /* kinfo.c: the namespace walk */
void acpi_irqtest_start(const char *what);       /* irqtest.c: acpitest=irq|storm */

/* Helpers (bringup.c). */
int acpi_eval_int(void *handle, const char *path, uint64_t *out);   /* 0 ok */
const char *acpi_path(void *handle, char *buf, size_t cap);         /* "\_SB_.PCI0" */
const char *acpi_status_str(uint32_t status);
#endif
