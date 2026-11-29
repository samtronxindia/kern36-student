/* USB host stack (xHCI, hubs, HID keyboards, mass storage). Implemented by USB
 * (kernel/drivers/usb/, design notes in docs/usb.md). This is the interface for the rest of
 * the kernel; the drivers' internal interface is kernel/drivers/usb/usb_internal.h.
 *
 * Integration (see docs/usb.md "Integration"):
 *   kmain:            usb_init(bi) after nvme_init() and before vfs_mount_root(), so that a
 *                     root filesystem on a USB stick is found. This is the only call needed.
 *   usb_start():      optional. The hotplug thread "usbd" starts by itself at the first timer
 *                     tick that finds the idle thread running (after init got PID 1); an
 *                     explicit usb_start() in userspace_start (after init is created, before
 *                     sched_start) only starts it a little earlier.
 * Both are no-ops on a machine without an xHCI controller and with "usb=off". */
#ifndef KERNEL_USB_H
#define KERNEL_USB_H
#include <stddef.h>
#include <bootinfo.h>

/* Find every xHCI controller (PCI 0c.03.30), take it over from the firmware, enumerate what
 * is plugged in (hubs included), bind keyboards and sticks, wait (bounded, a few seconds at
 * most, early exit) for sticks to become ready and registers them as block devices. Silent
 * and immediate when there is no controller. Command line: usb=off|poll|intx|msi|msix
 * (+ ",debug"), usbkbd=report (force report-protocol parsing on boot keyboards). */
void usb_init(const struct boot_info *bi);

/* Start the hotplug thread "usbd" now (normally it starts by itself, see above). Call only
 * after init was created (so init keeps PID 1). Safe to call more than once. Until usbd
 * runs, devices plugged in after boot wait. */
void usb_start(void);

/* Process pending controller events and keyboard repeat now. For polling loops that run
 * without the scheduler's tick (the kernel shell fallback): safe from any context. */
void usb_poll(void);

/* Text for k36_kinfo (K36_KINFO_USB, K36_KINFO_USB_DESC in <kernel/kinfo.h>): a kmalloc'd
 * NUL-terminated string (caller kfree()s it) and its length in *len; NULL when there is no
 * USB controller or no memory. */
char *usb_kinfo_text(int what, size_t *len);
#endif
