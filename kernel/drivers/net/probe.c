/* Network cards kern36 has no driver for: say so at boot, clearly, instead of silently
 * having no network. In particular the Acer Nitro 5's Realtek RTL8111/8168 family (PCI
 * 10ec:8168) - QEMU cannot emulate it, so a driver could not be tested; docs/network.md
 * ("Real hardware") lists what one would need - and Wi-Fi adapters, which are out of scope.
 * Owned by NETWORK. */
#include <kernel/net.h>
#include <kernel/pci.h>
#include <kernel/printk.h>

int e1000_drives(const struct pci_device *d);

static const struct { uint16_t vendor, device; const char *name; } known[] = {
    { 0x10ec, 0x8168, "Realtek RTL8111/8168/8411 PCIe Gigabit Ethernet" },
    { 0x10ec, 0x8161, "Realtek RTL8111/8168 PCIe Gigabit Ethernet" },
    { 0x10ec, 0x8136, "Realtek RTL810xE PCIe Fast Ethernet" },
    { 0x10ec, 0x8125, "Realtek RTL8125 2.5GbE" },
    { 0x10ec, 0x8139, "Realtek RTL8139 Fast Ethernet" },
    { 0x1969, 0xe0b1, "Qualcomm Atheros Killer E2400 Gigabit Ethernet" },
    { 0x1969, 0xe0c1, "Qualcomm Atheros Killer E2500 Gigabit Ethernet" },
    { 0x1af4, 0x1000, "virtio-net (legacy/transitional)" },
    { 0x1af4, 0x1041, "virtio-net (modern)" },
};

/* virtio-net is not implemented (see docs/network.md); the probe only reports it. */
int virtio_net_probe_all(void) { return 0; }

void nic_report_unsupported(void) {
    for (int i = 0; i < pci_device_count(); i++) {
        const struct pci_device *d = pci_get_device(i);
        if (d->class_code != 0x02 || e1000_drives(d)) continue;   /* network controllers */
        const char *name = NULL;
        for (unsigned k = 0; k < sizeof known / sizeof known[0]; k++)
            if (known[k].vendor == d->vendor_id && known[k].device == d->device_id) name = known[k].name;
        int wifi = d->subclass == 0x80 || d->subclass == 0x07;    /* "other" (Wi-Fi), 802.11 */
        if (!name) name = wifi ? "wireless network adapter" : "network controller";
        kprintf("net: %02x:%02x.%x %04x:%04x %s: no driver yet%s\n", d->bus, d->dev, d->func,
                d->vendor_id, d->device_id, name,
                wifi ? " (Wi-Fi is out of scope, see docs/network.md)"
                     : " (see docs/network.md; in QEMU/UTM choose an Intel e1000/e1000e card)");
    }
}
