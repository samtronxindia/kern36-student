/* Boot-time tests of PCI interrupt routing, selected with acpitest=irq or acpitest=storm
 * (kernel/tests/acpi/run_acpi_tests.py uses them). They need an Intel 8254x/8257x NIC
 * (QEMU -device e1000 / e1000e) that the network stack is not using: boot with net=off.
 *
 *   irq   : route each NIC's INTA through irq_register_pci, make the NIC raise an interrupt
 *           5 times (ICS = interrupt cause set, Intel 8254x SDM 13.4.19), count them in the
 *           handler, which acknowledges by reading ICR (read-to-clear). One line per NIC:
 *           "acpitest: irq 00:02.0 GSI 22: 5/5 PASS".
 *   storm : the same, but the handler does NOT acknowledge: the level-triggered line stays
 *           asserted, and the storm protection in gsi.c must mask it (log line) instead of
 *           letting the machine hang. Then the test acknowledges and reports. */
#include "acpi_internal.h"
#include <kernel/acpi_irq.h>
#include <kernel/io.h>
#include <kernel/mm.h>
#include <kernel/pci.h>
#include <kernel/printk.h>
#include <kernel/string.h>
#include <kernel/timer.h>

#define E1K_ICR 0x00C0
#define E1K_ICS 0x00C8
#define E1K_IMS 0x00D0
#define E1K_IMC 0x00D8
#define E1K_LSC 0x0004

struct nic { volatile uint8_t *regs; volatile uint32_t irqs; int ack; };

static uint32_t rd(struct nic *n, uint32_t r) { return mmio_read32((const void *)(n->regs + r)); }
static void wr(struct nic *n, uint32_t r, uint32_t v) { mmio_write32((void *)(n->regs + r), v); }

static void nic_irq(struct interrupt_frame *f, void *ctx) {
    (void)f;
    struct nic *n = ctx;
    if (!n->ack) { n->irqs++; return; }          /* storm test: leave the cause set */
    if (rd(n, E1K_ICR)) n->irqs++;               /* reading ICR clears it: line deasserts */
}

static int is_e1000(const struct pci_device *d) {
    if (d->vendor_id != 0x8086) return 0;
    switch (d->device_id) {
    case 0x100e: case 0x100f: case 0x10d3: case 0x1004: case 0x100c: return 1;
    default: return 0;
    }
}

static void test_one(const struct pci_device *d, int storm) {
    char name[16];
    ksnprintf(name, sizeof name, "%02x:%02x.%x", d->bus, d->dev, d->func);
    uint64_t size;
    int mmio;
    uint64_t bar = pci_bar(d, 0, &size, &mmio);
    if (!bar || !mmio) { kprintf("acpitest: %s: no MMIO BAR0\n", name); return; }
    struct nic *n = kzalloc(sizeof *n);
    if (!n) return;
    n->regs = vmm_map_mmio(bar, 0x10000);
    n->ack = !storm;
    pci_write16(d, 0x04, (uint16_t)((pci_read16(d, 0x04) | 0x2) & ~0x400));  /* MEM on, INTx on */
    wr(n, E1K_IMC, 0xFFFFFFFF);
    (void)rd(n, E1K_ICR);
    uint32_t gsi = 0;
    int level = 0, low = 0;
    acpi_pci_route(d, &gsi, &level, &low);
    int vec = irq_register_pci(d, nic_irq, n);
    if (vec < 0) { kprintf("acpitest: %s %s: irq_register_pci failed (%d) FAIL\n", storm ? "storm" : "irq", name, vec); return; }
    wr(n, E1K_IMS, E1K_LSC);
    if (!storm) {
        int got = 0;
        for (int i = 0; i < 5; i++) {
            uint32_t before = n->irqs;
            wr(n, E1K_ICS, E1K_LSC);
            for (int ms = 0; ms < 100 && n->irqs == before; ms++) timer_sleep_ms(1);
            if (n->irqs != before) got++;
        }
        kprintf("acpitest: irq %s GSI %u vector 0x%x: %d/5 %s\n", name, gsi, vec, got, got == 5 ? "PASS" : "FAIL");
    } else {
        wr(n, E1K_ICS, E1K_LSC);
        timer_sleep_ms(300);                      /* survive at all = the storm was stopped */
        uint32_t a = n->irqs;
        timer_sleep_ms(100);
        uint32_t b = n->irqs;
        kprintf("acpitest: storm %s GSI %u: %u interrupts, then %s -> %s\n", name, gsi, a,
                a == b ? "silent (masked)" : "still firing", a > 100 && a == b ? "PASS" : "FAIL");
    }
    wr(n, E1K_IMC, 0xFFFFFFFF);
    (void)rd(n, E1K_ICR);
    irq_unregister_pci(d, nic_irq, n);
    pci_write16(d, 0x04, (uint16_t)(pci_read16(d, 0x04) | 0x400));        /* INTx off again */
}

void acpi_irqtest_start(const char *what) {
    int storm = !strcmp(what, "storm");
    if (!storm && strcmp(what, "irq")) { kprintf("acpitest: unknown test '%s'\n", what); return; }
    const char *cl = acpi_bootinfo && acpi_bootinfo->cmdline ? acpi_bootinfo->cmdline : "";
    int net_off = 0;
    for (const char *p = cl; *p; p++) if (!strncmp(p, "net=off", 7)) net_off = 1;
    if (!net_off) { kprintf("acpitest: needs net=off (the NIC must not be in use); skipped\n"); return; }
    int n = 0;
    for (int i = 0; i < pci_device_count(); i++) {
        const struct pci_device *d = pci_get_device(i);
        if (!is_e1000(d)) continue;
        test_one(d, storm);
        n++;
        if (storm) break;                          /* one storm is enough */
    }
    kprintf("acpitest: %s done, %d device(s)\n", what, n);
}
