/* Text for the ACPI k36_kinfo codes (<kernel/kinfo.h>: K36_KINFO_ACPI_*), used by the user
 * programs acpi and lsacpi. The system call itself is kernel/fs/sys_kinfo.c (I/O), which
 * calls acpi_kinfo() for these codes. Runs in the calling process's context: ACPI methods
 * (_BST, _PSR, _TMP, _STA) are evaluated right here, so the values are fresh. */
#include "acpi.h"
#include "accommon.h"
#include "acpi_internal.h"
#include <kernel/acpi.h>
#include <kernel/kinfo.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/string.h>
#include <stdarg.h>

#define ENODATA_ 61
#define EINVAL_ 22
#define ENOMEM_ 12

void acpi_tprintf(struct acpi_text *t, const char *fmt, ...) {
    char line[320];
    va_list ap;
    va_start(ap, fmt);
    int n = kvsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (n < 0 || t->oom) return;
    if ((size_t)n >= sizeof line) n = sizeof line - 1;
    if (t->len + (size_t)n + 1 > t->cap) {
        size_t nc = t->cap ? t->cap * 2 : 2048;
        while (nc < t->len + (size_t)n + 1) nc *= 2;
        char *nb = kmalloc(nc);
        if (!nb) { t->oom = 1; return; }
        if (t->buf) { memcpy(nb, t->buf, t->len); kfree(t->buf); }
        t->buf = nb;
        t->cap = nc;
    }
    memcpy(t->buf + t->len, line, (size_t)n);
    t->len += (size_t)n;
    t->buf[t->len] = 0;
}

static ACPI_STATUS dev_cb(ACPI_HANDLE h, UINT32 level, void *ctx, void **ret) {
    (void)level; (void)ret;
    struct acpi_text *t = ctx;
    ACPI_OBJECT_TYPE type;
    if (ACPI_FAILURE(AcpiGetType(h, &type))) return AE_OK;
    const char *tn = type == ACPI_TYPE_DEVICE ? "device" : type == ACPI_TYPE_PROCESSOR ? "processor" :
                     type == ACPI_TYPE_THERMAL ? "thermal" : type == ACPI_TYPE_POWER ? "power" : NULL;
    if (!tn) return AE_OK;
    char path[96], hid[24] = "-", uid[24] = "-", cids[96] = "-";
    acpi_path(h, path, sizeof path);
    ACPI_DEVICE_INFO *info = NULL;
    if (ACPI_SUCCESS(AcpiGetObjectInfo(h, &info))) {
        if ((info->Valid & ACPI_VALID_HID) && info->HardwareId.Length) strlcpy(hid, info->HardwareId.String, sizeof hid);
        if ((info->Valid & ACPI_VALID_UID) && info->UniqueId.Length) strlcpy(uid, info->UniqueId.String, sizeof uid);
        if ((info->Valid & ACPI_VALID_CID) && info->CompatibleIdList.Count) {
            size_t pos = 0;
            for (uint32_t i = 0; i < info->CompatibleIdList.Count && pos + 1 < sizeof cids; i++)
                pos += (size_t)ksnprintf(cids + pos, sizeof cids - pos, "%s%s", i ? "," : "",
                                         info->CompatibleIdList.Ids[i].String);
        }
        AcpiOsFree(info);
    }
    for (char *c = uid; *c; c++) if (*c == ' ') *c = '_';
    /* _STA: absent means "present, enabled, shown, functioning" (0xF), ACPI 6.5 6.3.7. */
    uint64_t sta = 0xF;
    if (type == ACPI_TYPE_DEVICE || type == ACPI_TYPE_PROCESSOR) {
        uint64_t v;
        if (acpi_eval_int(h, "_STA", &v) == 0) sta = v;
    } else if (type == ACPI_TYPE_POWER) {
        uint64_t v;
        if (acpi_eval_int(h, "_STA", &v) == 0) sta = v;   /* power resource: 1 = on */
    }
    acpi_tprintf(t, "%s %s %s 0x%lx %s %s\n", path, tn, hid, (unsigned long)sta, uid, cids);
    return AE_OK;
}

void acpi_devices_report(struct acpi_text *t) {
    acpi_tprintf(t, "# PATH TYPE HID STATUS UID CIDS\n");
    AcpiWalkNamespace(ACPI_TYPE_ANY, ACPI_ROOT_OBJECT, ACPI_UINT32_MAX, dev_cb, NULL, t, NULL);
}

uint64_t acpi_boot_cost_ns(void);
uint32_t acpi_power_button_presses(void);

static void status_report(struct acpi_text *t) {
    static const char *modes[] = { "off", "tables", "full" };
    acpi_tprintf(t, "mode %s\nacpica_version %x\nboot_ms %lu\n", modes[acpi_mode], ACPI_CA_VERSION,
                 acpi_boot_cost_ns() / 1000000);
    if (acpi_mode == ACPI_MODE_OFF) return;
    acpi_tprintf(t, "tables %u\n", AcpiGbl_RootTableList.CurrentTableCount);
    if (acpi_mode != ACPI_MODE_FULL) return;
    acpi_tprintf(t, "sci_irq %u\nsci_events %u\ngpe_events %u\npower_button_events %u\n"
                 "power_button_presses %u\nsleep_button_events %u\ndeferred_work %lu\nacpid_pid %d\n",
                 (unsigned)AcpiGbl_FADT.SciInterrupt, AcpiSciCount, AcpiGpeCount,
                 AcpiFixedEventCount[ACPI_EVENT_POWER_BUTTON], acpi_power_button_presses(),
                 AcpiFixedEventCount[ACPI_EVENT_SLEEP_BUTTON], acpi_defer_count(), acpi_worker_pid());
    acpi_notify_report(t);
    acpi_ec_report(t);
}

char *acpi_kinfo(int what, unsigned long *len, long *err) {
    struct acpi_text t = { 0, 0, 0, 0 };
    *len = 0;
    *err = 0;
    if (what != K36_KINFO_ACPI_STATUS && acpi_mode != ACPI_MODE_FULL) { *err = -ENODATA_; return NULL; }
    switch (what) {
    case K36_KINFO_ACPI_POWER:   acpi_battery_report(&t); break;
    case K36_KINFO_ACPI_THERMAL: acpi_thermal_report(&t); break;
    case K36_KINFO_ACPI_DEVICES: acpi_devices_report(&t); break;
    case K36_KINFO_ACPI_PCIIRQ:  acpi_pci_irq_report(&t); break;
    case K36_KINFO_ACPI_IRQS:    acpi_gsi_report(&t); break;
    case K36_KINFO_ACPI_STATUS:  status_report(&t); break;
    default: *err = -EINVAL_; return NULL;
    }
    if (t.oom) { kfree(t.buf); *err = -ENOMEM_; return NULL; }
    if (!t.buf) { t.buf = kzalloc(1); if (!t.buf) { *err = -ENOMEM_; return NULL; } }
    *len = t.len;
    return t.buf;
}
