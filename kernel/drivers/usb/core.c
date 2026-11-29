/* USB core: device enumeration (USB 2.0 chapter 9, xHCI 1.2 4.3), standard requests,
 * configuration parsing, class-driver binding, device removal, the hotplug thread "usbd",
 * k36_kinfo text for lsusb, the command line, and DMA bookkeeping.
 *
 * Life of a device (see docs/usb.md for the long version):
 *   port reports a connection -> 100 ms debounce -> port reset -> 10 ms recovery ->
 *   Enable Slot -> Address Device (EP0 with a guessed max packet size) -> 2 ms ->
 *   GET_DESCRIPTOR(device, 8 bytes) -> fix EP0's max packet size (Evaluate Context) ->
 *   GET_DESCRIPTOR(device, 18) -> GET_DESCRIPTOR(configuration) -> strings ->
 *   Configure Endpoint (every non-isochronous endpoint of alternate setting 0) ->
 *   SET_CONFIGURATION -> a class driver per interface (hub, HID keyboard, mass storage).
 * Removal: the port reports a disconnect -> the device and everything behind it is marked
 * gone at once (transfers fail with -ENODEV) -> usbd: children first, Disable Slot (the
 * controller stops using the device's memory), drivers' disconnect, memory freed. */
#include "usb_internal.h"
#include <stdarg.h>
#include <kernel/io.h>
#include <kernel/kerrno.h>
#include <kernel/kinfo.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/proc.h>
#include <kernel/sched.h>
#include <kernel/storage.h>
#include <kernel/string.h>
#include <kernel/timer.h>
#include <kernel/usb.h>

int usb_debug;
int usb_kbd_force_report;
volatile long usb_dma_pages;

static struct wait_queue usbd_wq;
static volatile int usbd_work;
static int usbd_pid, usbd_start_failed;
static int usb_active;          /* at least one controller */
static uint32_t next_dev_id;
static int tick_hooked;

/* ---- small helpers ---- */
uint64_t usb_now_ms(void) { return timer_ns() / 1000000ULL; }

void usb_sleep_ms(uint64_t ms) { sched_sleep_ms(ms); }   /* falls back to timer_sleep_ms at boot */

void usb_wake_usbd(void) {
    usbd_work = 1;
    if (usbd_pid > 0) wq_wake_all(&usbd_wq);
}

const char *usb_speed_name(int speed) {
    switch (speed) {
    case USB_SPEED_LOW: return "low";
    case USB_SPEED_FULL: return "full";
    case USB_SPEED_HIGH: return "high";
    case USB_SPEED_SUPER: return "super";
    case USB_SPEED_SUPERPLUS: return "super+";
    default: return "?";
    }
}

const char *usb_err_name(int s) {
    switch (s) {
    case 0: return "ok";
    case USB_ESTALL: return "stall";
    case USB_EPROTO: return "transaction error";
    case USB_EOVERFLOW: return "babble";
    case USB_ENODEV: return "device gone";
    case USB_ESHUTDOWN: return "controller dead";
    case USB_ETIMEDOUT: return "timeout";
    case USB_ENOMEM: return "out of memory";
    case USB_EINVAL: return "invalid";
    case USB_EBUSY: return "busy";
    default: return s <= -1000 ? "command failed" : "I/O error";
    }
}

const char *usb_class_name(int cls) {
    switch (cls) {
    case 0x00: return "(per interface)";
    case 0x01: return "audio";
    case 0x02: return "communications";
    case 0x03: return "HID";
    case 0x05: return "physical";
    case 0x06: return "image";
    case 0x07: return "printer";
    case 0x08: return "mass storage";
    case 0x09: return "hub";
    case 0x0A: return "CDC data";
    case 0x0B: return "smart card";
    case 0x0D: return "content security";
    case 0x0E: return "video";
    case 0x0F: return "personal healthcare";
    case 0x10: return "audio/video";
    case 0x11: return "billboard";
    case 0x12: return "USB-C bridge";
    case 0xDC: return "diagnostic";
    case 0xE0: return "wireless";
    case 0xEF: return "miscellaneous";
    case 0xFE: return "application specific";
    case 0xFF: return "vendor specific";
    default: return "unknown";
    }
}

/* ---- DMA memory ---- */
int usb_dma_alloc(struct xhci *hc, struct usb_dma *d, uint32_t pages) {
    struct dma_buf b;
    if (dma_alloc(&b, pages, hc && !hc->ac64)) { d->phys = 0; d->virt = NULL; d->pages = 0; return USB_ENOMEM; }
    d->phys = b.phys;
    d->virt = b.virt;
    d->pages = (uint32_t)b.pages;
    __atomic_add_fetch(&usb_dma_pages, (long)pages, __ATOMIC_RELAXED);
    return 0;
}

int usb_dma_alloc_aligned(struct xhci *hc, struct usb_dma *d, uint32_t pages, uint32_t align) {
    /* Over-allocate, keep the aligned middle, give the head and tail back to the pmm. */
    struct dma_buf b;
    uint32_t total = pages + align - 1;
    if (dma_alloc(&b, total, hc && !hc->ac64)) { d->phys = 0; d->virt = NULL; d->pages = 0; return USB_ENOMEM; }
    uint64_t a = ((uint64_t)align) * PAGE_SIZE;
    uint64_t start = (b.phys + a - 1) & ~(a - 1);
    uint64_t head = (start - b.phys) / PAGE_SIZE, tail = total - head - pages;
    if (head) pmm_free_pages(b.phys, head);
    if (tail) pmm_free_pages(start + (uint64_t)pages * PAGE_SIZE, tail);
    d->phys = start;
    d->virt = phys_to_virt(start);
    d->pages = pages;
    __atomic_add_fetch(&usb_dma_pages, (long)pages, __ATOMIC_RELAXED);
    return 0;
}

void usb_dma_free(struct usb_dma *d) {
    if (!d->phys) return;
    pmm_free_pages(d->phys, d->pages);
    __atomic_sub_fetch(&usb_dma_pages, (long)d->pages, __ATOMIC_RELAXED);
    d->phys = 0;
    d->virt = NULL;
    d->pages = 0;
}

/* ---- reference counting and removal marking ---- */
static int live_devices;

void usb_get(struct usb_device *d) { d->refs++; }

void usb_put(struct usb_device *d) {
    if (--d->refs > 0) return;
    kfree(d->cfg);
    kfree(d);
    live_devices--;
}

static int is_behind(const struct usb_device *c, const struct usb_device *d) {
    for (const struct usb_device *p = c->parent; p; p = p->parent)
        if (p == d) return 1;
    return 0;
}

/* Interrupts disabled. Everything behind a removed hub is removed too. */
void usb_mark_gone(struct usb_device *d) {
    if (!d) return;
    if (!d->gone) {
        d->gone = 1;
        xhci_fail_xfers(d, USB_ENODEV);
    }
    for (struct usb_device *c = d->hc->devices; c; c = c->next) {
        if (!c->gone && is_behind(c, d)) {
            c->gone = 1;
            xhci_fail_xfers(c, USB_ENODEV);
        }
    }
    usb_wake_usbd();
}

/* ---- synchronous transfers ---- */
int usb_control(struct usb_device *d, uint8_t rt, uint8_t req, uint16_t value, uint16_t index,
                void *data, uint16_t len, uint64_t timeout_ms) {
    if (len > PAGE_SIZE) return USB_EINVAL;
    if (d->gone) return USB_ENODEV;
    struct usb_xfer x;
    memset(&x, 0, sizeof x);
    x.dev = d;
    x.dci = 1;
    x.control = 1;
    x.dir_in = (rt & USB_RT_IN) != 0;
    x.setup.bmRequestType = rt;
    x.setup.bRequest = req;
    x.setup.wValue = value;
    x.setup.wIndex = index;
    x.setup.wLength = len;
    x.buf = d->ctrl_buf.virt;
    x.buf_phys = d->ctrl_buf.phys;
    x.len = len;
    if (!x.dir_in && len) memcpy(d->ctrl_buf.virt, data, len);
    /* EP0 may be busy with an asynchronous LED update (HID): wait for it, bounded. */
    int r;
    uint64_t end = usb_now_ms() + 1000;
    for (;;) {
        r = xhci_submit(&x);
        if (r != USB_EBUSY || usb_now_ms() > end) break;
        uint64_t f = irq_save();
        xhci_process_events(d->hc);
        irq_restore(f);
        timer_udelay(10);
    }
    if (r) return r;
    r = xhci_wait(&x, timeout_ms);
    if (r) {
        if (r != USB_ENODEV && r != USB_ESHUTDOWN && r != USB_ETIMEDOUT) xhci_ep_recover(d, 1);
        USB_DBG("usb %s: control %02x %02x %04x %04x len %u: %s (code %u)\n", d->path, rt, req,
                value, index, len, usb_err_name(r), x.cc);
        return r;
    }
    if (x.dir_in && x.actual) memcpy(data, d->ctrl_buf.virt, x.actual);
    return (int)x.actual;
}

int usb_xfer_sync(struct usb_device *d, int dci, void *virt, uint64_t phys, uint32_t len,
                  uint64_t timeout_ms, uint32_t *actual) {
    struct usb_xfer x;
    memset(&x, 0, sizeof x);
    x.dev = d;
    x.dci = (uint8_t)dci;
    x.dir_in = (uint8_t)(dci & 1);
    x.buf = virt;
    x.buf_phys = phys;
    x.len = len;
    if (actual) *actual = 0;
    int r = xhci_submit(&x);
    if (r) return r;
    r = xhci_wait(&x, timeout_ms);
    if (actual) *actual = x.actual;
    if (r && r != USB_ENODEV && r != USB_ESHUTDOWN && r != USB_ETIMEDOUT) xhci_ep_recover(d, dci);
    return r;
}

/* CLEAR_FEATURE(ENDPOINT_HALT) (USB 2.0 9.4.1) resets the device side of the endpoint
 * (halt and data toggle); xhci_ep_reinit resets the host side to match. */
int usb_clear_halt(struct usb_device *d, int dci) {
    int r = usb_control(d, USB_RT_STD | USB_RT_EP, USB_REQ_CLEAR_FEATURE, USB_FEATURE_ENDPOINT_HALT,
                        d->ep[dci].addr, NULL, 0, 5000);
    int r2 = xhci_ep_reinit(d, dci);
    return r < 0 ? r : r2;
}

int usb_get_descriptor(struct usb_device *d, uint8_t type, uint8_t index, uint16_t lang, void *buf, uint16_t len) {
    /* USB 2.0 9.2.6.4: a device returns the data of a standard request within 500 ms and
     * the status within 50 ms more; 2 s leaves room for slow devices without letting a
     * dead one stall enumeration (and the boot) for long. */
    return usb_control(d, USB_RT_IN | USB_RT_STD | USB_RT_DEV, USB_REQ_GET_DESCRIPTOR,
                       (uint16_t)(type << 8 | index), lang, buf, len, 2000);
}

/* String descriptors are UTF-16LE (USB 2.0 9.6.7); keep ASCII, '?' for the rest. */
int usb_get_string(struct usb_device *d, uint8_t index, char *out, size_t cap) {
    out[0] = 0;
    if (!index || !d->langid || cap < 2) return -1;
    uint8_t b[256];
    int r = usb_get_descriptor(d, USB_DT_STRING, index, d->langid, b, 2);
    if (r < 0) return r;
    if (r < 2 || b[1] != USB_DT_STRING || b[0] < 2) return -1;
    r = usb_get_descriptor(d, USB_DT_STRING, index, d->langid, b, b[0]);
    if (r < 0) return r;
    if (r < 2) return -1;
    size_t n = 0;
    for (int i = 2; i + 1 < r && n + 1 < cap; i += 2) {
        uint16_t c = (uint16_t)(b[i] | b[i + 1] << 8);
        if (c == 0) break;
        out[n++] = (c >= 0x20 && c < 0x7F) ? (char)c : '?';
    }
    while (n && out[n - 1] == ' ') n--;
    out[n] = 0;
    size_t s = 0;
    while (out[s] == ' ') s++;
    if (s) memmove(out, out + s, n - s + 1);
    return (int)(n - s);
}

/* ---- enumeration ---- */
static void parse_config(struct usb_device *d) {
    const uint8_t *p = d->cfg, *end = d->cfg + d->cfg_len;
    struct usb_interface *cur = NULL;
    d->nintf = 0;
    while (p + 2 <= end) {
        uint8_t len = p[0], type = p[1];
        if (len < 2 || p + len > end) break;
        if (type == USB_DT_INTERFACE && len >= 9) {
            cur = NULL;
            if (p[3] != 0) {                          /* alternate setting: count it only */
                for (int i = 0; i < d->nintf; i++)
                    if (d->intf[i].num == p[2]) d->intf[i].nalt++;
            } else if (d->nintf < USB_MAX_INTF) {
                cur = &d->intf[d->nintf++];
                cur->dev = d;
                cur->num = p[2];
                cur->cls = p[5];
                cur->sub = p[6];
                cur->proto = p[7];
                cur->nalt = 1;
                cur->extra = p + len;
                cur->extra_len = 0;
            }
        } else if (cur) {
            if (type == USB_DT_ENDPOINT && len >= 7 && cur->nep < USB_MAX_EP_PER_INTF) {
                struct usb_ep_info *e = &cur->ep[cur->nep++];
                e->addr = p[2];
                e->attr = p[3];
                e->maxp = (uint16_t)(p[4] | p[5] << 8);
                e->interval = p[6];
            } else if (type == USB_DT_SS_EP_COMP && len >= 6 && cur->nep) {
                struct usb_ep_info *e = &cur->ep[cur->nep - 1];
                e->ss_burst = p[2];
                e->ss_attr = p[3];
                e->ss_bpi = (uint16_t)(p[4] | p[5] << 8);
            }
            cur->extra_len = (uint16_t)(p + len - cur->extra);
        }
        p += len;
    }
}

/* Endpoints of every interface's default alternate setting get a transfer ring and go into
 * the Configure Endpoint command. Isochronous ones are not supported (left out). */
static int setup_endpoints(struct usb_device *d) {
    for (int i = 0; i < d->nintf; i++) {
        struct usb_interface *in = &d->intf[i];
        for (int k = 0; k < in->nep; k++) {
            struct usb_ep_info *e = &in->ep[k];
            int dci = usb_ep_dci(e->addr);
            if (dci < 2 || dci > 31) continue;
            if ((e->attr & 3) == USB_EP_ISOC) {
                USB_DBG("usb %s: isochronous endpoint 0x%02x not supported, skipped\n", d->path, e->addr);
                continue;
            }
            struct usb_ep *ep = &d->ep[dci];
            if (ep->enabled) continue;
            ep->dci = (uint8_t)dci;
            ep->addr = e->addr;
            ep->attr = e->attr;
            ep->maxp = e->maxp;
            ep->interval = e->interval;
            ep->ss_burst = e->ss_burst;
            ep->ss_bpi = e->ss_bpi;
            if ((ep->maxp & 0x7FF) == 0) continue;
            if (xhci_ring_alloc(d->hc, &ep->ring)) return USB_ENOMEM;
            ep->enabled = 1;
        }
    }
    return 0;
}

static void free_device_memory(struct usb_device *d) {
    for (int dci = 1; dci < 32; dci++) {
        if (d->ep[dci].ring.trbs) xhci_ring_free(&d->ep[dci].ring);
        d->ep[dci].enabled = 0;
    }
    usb_dma_free(&d->ctx_out);
    usb_dma_free(&d->ctx_in);
    usb_dma_free(&d->ctrl_buf);
}

static const struct usb_driver *const drivers[] = { &usb_hub_driver, &usb_hid_driver, &usb_msc_driver };

static int id_matches(const struct usb_device_id *id, const struct usb_interface *in) {
    if (id->vid && id->vid != usb_vid(in->dev)) return 0;
    if (id->pid && id->pid != usb_pid(in->dev)) return 0;
    if (id->cls >= 0 && id->cls != in->cls) return 0;
    if (id->sub >= 0 && id->sub != in->sub) return 0;
    if (id->proto >= 0 && id->proto != in->proto) return 0;
    return 1;
}

static void bind_drivers(struct usb_device *d) {
    for (int i = 0; i < d->nintf && !d->gone; i++) {
        struct usb_interface *in = &d->intf[i];
        for (unsigned k = 0; k < sizeof drivers / sizeof drivers[0] && !in->driver; k++) {
            const struct usb_driver *drv = drivers[k];
            for (const struct usb_device_id *id = drv->ids; id->cls != -2; id++) {
                if (!id_matches(id, in)) continue;
                if (drv->probe(in) == 0) in->driver = drv;
                break;
            }
        }
        if (!in->driver)
            kprintf("usb %s: interface %u (class %02x.%02x.%02x, %s): no driver, left alone\n", d->path,
                    in->num, in->cls, in->sub, in->proto, usb_class_name(in->cls));
    }
}

static void set_port_owner(struct usb_device *d, struct usb_device *val);

/* Enumerate the device on a port that was just reset. NULL if it failed (logged). */
struct usb_device *usb_new_device(struct xhci *hc, struct usb_device *parent, int port, int speed, int psiv) {
    struct usb_device *d = kzalloc(sizeof *d);
    if (!d) return NULL;
    live_devices++;
    d->hc = hc;
    d->parent = parent;
    d->port = (uint8_t)port;
    d->speed = (uint8_t)speed;
    d->psiv = (uint8_t)psiv;
    d->refs = 1;
    d->id = ++next_dev_id;
    if (parent) {
        d->root_port = parent->root_port;
        d->hubs_above = (uint8_t)(parent->hubs_above + 1);
        d->route = parent->route | ((uint32_t)(port > 15 ? 15 : port) << (4 * parent->hubs_above));
        /* Split transactions (USB 2.0 11.14): a LS/FS device behind a high-speed hub is
         * reached through that hub's transaction translator. */
        if ((speed == USB_SPEED_LOW || speed == USB_SPEED_FULL) && parent->speed == USB_SPEED_HIGH) {
            d->tt_slot = (uint8_t)parent->slot;
            d->tt_port = (uint8_t)port;
            d->tt_mtt = parent->mtt;
        } else if (parent->tt_slot) {
            d->tt_slot = parent->tt_slot;
            d->tt_port = parent->tt_port;
            d->tt_mtt = parent->tt_mtt;
        }
        ksnprintf(d->path, sizeof d->path, "%s.%d", parent->path, port);
    } else {
        d->root_port = (uint8_t)port;
        ksnprintf(d->path, sizeof d->path, "%d-%d", hc->bus, port);
    }
    set_port_owner(d, d);       /* from now on a disconnect on the port marks d gone */

    const char *why = "out of memory";
    int r, slot = xhci_enable_slot(hc);
    if (slot < 0) { why = "no device slot"; goto fail; }
    d->slot = slot;
    if (usb_dma_alloc(hc, &d->ctx_out, 1) || usb_dma_alloc(hc, &d->ctx_in, 1) ||
        usb_dma_alloc(hc, &d->ctrl_buf, 1) || xhci_ring_alloc(hc, &d->ep[1].ring))
        goto fail;
    d->ep[1].dci = 1;
    d->ep[1].enabled = 1;
    /* EP0 max packet before we know better (USB 2.0 5.5.3): LS 8, FS 8..64 (probe with 8),
     * HS 64, SS 512. */
    d->ep[1].maxp = speed >= USB_SPEED_SUPER ? 512 : speed == USB_SPEED_HIGH ? 64 : 8;
    uint64_t f = irq_save();
    ((uint64_t *)hc->dcbaa.virt)[slot] = d->ctx_out.phys;
    hc->slots[slot] = d;
    d->next = hc->devices;
    hc->devices = d;
    irq_restore(f);

    if (d->gone) { why = "unplugged"; goto fail; }
    if ((r = xhci_address_device(d)) != 0) { why = "Address Device failed"; goto fail; }
    usb_sleep_ms(2);            /* SET_ADDRESS recovery interval (USB 2.0 9.2.6.3) */
    r = usb_get_descriptor(d, USB_DT_DEVICE, 0, 0, d->ddesc, 8);
    if (r < 8 || d->ddesc[1] != USB_DT_DEVICE) { why = "no device descriptor"; goto fail; }
    uint16_t mp0 = d->ddesc[7];
    if (speed >= USB_SPEED_SUPER) mp0 = (uint16_t)(mp0 >= 5 && mp0 <= 12 ? 1u << mp0 : 512);
    else if (mp0 != 8 && mp0 != 16 && mp0 != 32 && mp0 != 64) mp0 = 8;
    if (mp0 != d->ep[1].maxp && (r = xhci_set_ep0_maxp(d, mp0)) != 0) { why = "Evaluate Context failed"; goto fail; }
    r = usb_get_descriptor(d, USB_DT_DEVICE, 0, 0, d->ddesc, 18);
    if (r < 18) { why = "short device descriptor"; goto fail; }

    uint8_t c9[9];
    r = usb_get_descriptor(d, USB_DT_CONFIG, 0, 0, c9, 9);
    if (r < 9 || c9[1] != USB_DT_CONFIG) { why = "no configuration descriptor"; goto fail; }
    uint16_t total = (uint16_t)(c9[2] | c9[3] << 8);
    if (total < 9) total = 9;
    if (total > PAGE_SIZE) total = PAGE_SIZE;
    d->cfg = kmalloc(total);
    if (!d->cfg) goto fail;
    r = usb_get_descriptor(d, USB_DT_CONFIG, 0, 0, d->cfg, total);
    if (r < 9) { why = "configuration descriptor read failed"; goto fail; }
    d->cfg_len = (uint16_t)r;

    uint8_t langs[8];
    if (d->ddesc[14] || d->ddesc[15] || d->ddesc[16]) {
        r = usb_get_descriptor(d, USB_DT_STRING, 0, 0, langs, sizeof langs);
        if (r >= 4) {
            d->langid = (uint16_t)(langs[2] | langs[3] << 8);
            for (int i = 2; i + 1 < r; i += 2)
                if ((langs[i] | langs[i + 1] << 8) == 0x0409) d->langid = 0x0409;   /* English (US) */
        }
        /* Strings are optional: after a timeout do not ask for more (a broken device
         * would cost 2 s per request). */
        char *dst[3] = { d->manufacturer, d->product, d->serial };
        for (int k = 0; k < 3; k++)
            if (usb_get_string(d, d->ddesc[14 + k], dst[k], sizeof d->manufacturer) == USB_ETIMEDOUT) break;
    }
    if (d->gone) { why = "unplugged"; goto fail; }

    parse_config(d);
    if (setup_endpoints(d)) goto fail;
    if ((r = xhci_configure_eps(d)) != 0) { why = "Configure Endpoint failed (bandwidth?)"; goto fail; }
    r = usb_control(d, USB_RT_STD | USB_RT_DEV, USB_REQ_SET_CONFIGURATION, d->cfg[5], 0, NULL, 0, 5000);
    if (r < 0) { why = "SET_CONFIGURATION failed"; goto fail; }
    d->configured = 1;
    kprintf("usb %s: %s-speed device %04x:%04x, class %02x.%02x.%02x, \"%s%s%s\", slot %d, address %u\n",
            d->path, usb_speed_name(speed), usb_vid(d), usb_pid(d), d->ddesc[4], d->ddesc[5], d->ddesc[6],
            d->manufacturer, d->manufacturer[0] && d->product[0] ? " " : "", d->product, d->slot, d->address);
    bind_drivers(d);
    return d;

fail:
    kprintf("usb %s: enumeration failed: %s%s\n", d->path, why, d->gone ? " (device gone)" : "");
    usb_disconnect(d);
    return NULL;
}

/* Remove a device (and, first, everything behind it). usbd/boot context. */
void usb_disconnect(struct usb_device *d) {
    struct xhci *hc = d->hc;
    uint64_t f = irq_save();
    usb_mark_gone(d);
    irq_restore(f);
    if (d->hub) hub_remove_children(d);
    int keep_memory = 0;
    if (d->slot) {
        /* Disable Slot (4.6.4): afterwards the controller no longer touches the device's
         * contexts, rings or buffers, so they can be freed. If it cannot be told (dead
         * controller still running), the memory is leaked rather than reused under it. */
        int r = hc->dead ? USB_ESHUTDOWN : xhci_disable_slot(hc, d->slot);
        if (r) {
            uint32_t sts = mmio_read32(hc->op + 4);
            keep_memory = !(sts == 0xFFFFFFFFu || (sts & 1));
        }
        f = irq_save();
        xhci_fail_xfers(d, USB_ENODEV);
        hc->slots[d->slot] = NULL;
        ((uint64_t *)hc->dcbaa.virt)[d->slot] = 0;
        irq_restore(f);
    }
    for (int i = 0; i < d->nintf; i++) {
        struct usb_interface *in = &d->intf[i];
        if (in->driver && in->driver->disconnect) in->driver->disconnect(in);
        in->driver = NULL;
        in->drvdata = NULL;
    }
    f = irq_save();
    for (struct usb_device **pp = &hc->devices; *pp; pp = &(*pp)->next)
        if (*pp == d) { *pp = d->next; break; }
    irq_restore(f);
    set_port_owner(d, NULL);
    if (d->configured) kprintf("usb %s: disconnected\n", d->path);
    if (keep_memory) kprintf("usb %s: controller unresponsive: %u+ DMA pages not freed\n", d->path, 4u);
    else free_device_memory(d);
    d->configured = 0;
    usb_put(d);
}

/* The xhci_port.dev / hub child pointer of d's port. */
static void set_port_owner(struct usb_device *d, struct usb_device *val) {
    if (d->parent) {
        hub_set_child(d->parent, d->port, val, val ? NULL : d);
    } else {
        struct xhci_port *p = &d->hc->ports[d->port - 1];
        uint64_t f = irq_save();
        if (val || p->dev == d) p->dev = val;
        irq_restore(f);
    }
}

/* Is a device behind a hub still there? The hub reports unplugs on its status-change
 * endpoint, which is only processed by usbd; a transfer waiting for an unplugged device
 * would otherwise wait for its full timeout. If an ancestor's port has a change pending,
 * ask the hub (GET_STATUS on its port). Returns 1 if d is gone. */
int usb_presence_check(struct usb_device *d) {
    static int busy;
    if (d->gone) return 1;
    if (busy) return 0;
    busy = 1;
    for (struct usb_device *c = d; c && c->parent && !d->gone; c = c->parent) {
        if (!hub_port_changed_pending(c->parent, c->port)) continue;
        if (hub_port_still_connected(c->parent, c->port) == 0) {
            uint64_t f = irq_save();
            usb_mark_gone(c);
            irq_restore(f);
        }
    }
    busy = 0;
    return d->gone;
}

/* ---- root ports and the work loop ---- */
static void root_port_work(struct xhci *hc, int port) {
    struct xhci_port *p = &hc->ports[port - 1];
    for (int round = 0; round < 5; round++) {
        p->changed = 0;
        xhci_port_ack(hc, port);
        int connected = xhci_port_connected(hc, port);
        if (p->dev && (p->dev->gone || !connected)) usb_disconnect(p->dev);
        if (!connected) { p->enum_failed = 0; return; }
        if (p->dev || p->enum_failed || hc->dead) return;
        /* Connect debounce (USB 2.0 7.1.7.3): the connection must be stable for 100 ms. */
        usb_sleep_ms(100);
        if (p->changed || !xhci_port_connected(hc, port)) continue;
        for (int attempt = 0; attempt < 2 && !hc->dead; attempt++) {
            int speed = 0, psiv = 0;
            int r = xhci_port_reset(hc, port, &speed, &psiv);
            if (r) {
                if (r != USB_ENODEV) kprintf("usb %d-%d: port reset failed (%s)\n", hc->bus, port, usb_err_name(r));
                break;
            }
            usb_sleep_ms(10);   /* reset recovery TRSTRCY (USB 2.0 7.1.7.5) */
            if (usb_new_device(hc, NULL, port, speed, psiv)) return;
            if (p->changed || !xhci_port_connected(hc, port)) break;
            if (attempt == 0) kprintf("usb %d-%d: retrying enumeration\n", hc->bus, port);
        }
        if (p->changed) continue;
        if (xhci_port_connected(hc, port) && !p->dev) {
            p->enum_failed = 1;
            kprintf("usb %d-%d: giving up on this device until it is re-plugged\n", hc->bus, port);
        }
        return;
    }
}

static void controller_dead(struct xhci *hc) {
    static const char *const why[] = { "?", "host system error (HSE: a DMA access failed)",
                                       "host controller error (HCE)", "registers read all ones (removed?)",
                                       "command ring stuck" };
    kprintf("xhci: bus %d: CONTROLLER FAILED: %s; all its devices are removed (no restart)\n", hc->bus,
            hc->dead >= 1 && hc->dead <= 4 ? why[hc->dead] : why[0]);
    for (;;) {
        struct usb_device *d = hc->devices;
        while (d && d->parent) d = d->next;           /* top-level devices; children go with them */
        if (!d) d = hc->devices;
        if (!d) break;
        usb_disconnect(d);
    }
}

static void usb_do_work(void) {
    for (struct xhci *hc = usb_hcs; hc; hc = hc->next) {
        if (hc->dead) {
            if (hc->running == 0 && hc->irq_mode) { controller_dead(hc); hc->irq_mode = NULL; }
            continue;
        }
        for (int port = 1; port <= hc->max_ports; port++)
            if (hc->ports[port - 1].changed) root_port_work(hc, port);
        /* Restart the scan after each piece of work (the list may have changed), bounded:
         * a device that keeps asking for work cannot keep usbd here for ever (the rest
         * waits for the next round, after usbd has let other processes run). */
        int restarts = 0;
    again:
        if (++restarts > 64) { usbd_work = 1; continue; }
        for (struct usb_device *d = hc->devices; d; d = d->next) {
            if (d->gone || !d->configured) continue;
            if (d->hub && hub_has_work(d)) {
                usb_get(d);
                hub_work(d);
                usb_put(d);
                goto again;
            }
            for (int i = 0; i < d->nintf; i++) {
                struct usb_interface *in = &d->intf[i];
                if (in->needs_recover && in->driver && in->driver->recover) {
                    in->needs_recover = 0;
                    usb_get(d);
                    in->driver->recover(in);
                    usb_put(d);
                    goto again;
                }
            }
        }
    }
}

static int work_pending(void) {
    if (usbd_work) return 1;
    for (struct xhci *hc = usb_hcs; hc; hc = hc->next) {
        if (hc->dead && hc->irq_mode) return 1;
        for (int p = 0; p < hc->max_ports; p++) if (hc->ports[p].changed) return 1;
        for (struct usb_device *d = hc->devices; d; d = d->next) if (d->hub && !d->gone && hub_has_work(d)) return 1;
    }
    return 0;
}

/* Missed events are not fatal: once a second usbd compares every root port with what it
 * believes is there. */
static void sweep_ports(void) {
    for (struct xhci *hc = usb_hcs; hc; hc = hc->next) {
        if (hc->dead) continue;
        for (int port = 1; port <= hc->max_ports; port++) {
            struct xhci_port *p = &hc->ports[port - 1];
            int c = xhci_port_connected(hc, port);
            uint32_t sc = xhci_portsc(hc, port);
            if ((c && !p->dev && !p->enum_failed) || (!c && p->dev) || (p->dev && p->dev->gone) ||
                (sc & ((1u << 17) | (1u << 18))))
                p->changed = 1;
        }
    }
}

static void usbd_main(void *arg) {
    (void)arg;
    for (;;) {
        uint64_t f = irq_save();
        int timed_out = 0;
        while (!usbd_work) {
            if (wq_sleep_timeout(&usbd_wq, 0, 1000) == -ETIMEDOUT) { timed_out = 1; break; }
        }
        usbd_work = 0;
        irq_restore(f);
        if (timed_out) sweep_ports();
        usb_do_work();
        /* usbd is not preemptible and interrupts can keep setting usbd_work (a flapping
         * port, a hub that reports changes all the time): let other processes run between
         * rounds so they cannot be starved. */
        sched_yield_cpu();
    }
}

void usb_start(void) {
    if (usbd_pid > 0 || !usb_active || usbd_start_failed) return;
    int pid = kthread_create("usbd", usbd_main, NULL, 0);
    if (pid < 0) {
        usbd_start_failed = 1;
        kprintf("usb: cannot start usbd (%d): devices plugged in later will not be seen\n", pid);
        return;
    }
    usbd_pid = pid;
    USB_DBG("usb: usbd started (pid %d)\n", pid);
    usb_wake_usbd();
}

static void usb_tick(void) {
    static uint64_t tick;
    tick++;
    xhci_tick(tick);
    hid_tick(usb_now_ms());
    /* Nobody called usb_start(): start usbd ourselves at the first tick that interrupts the
     * idle thread (pid 0, halted in "sti; hlt"). That is after userspace_start created init
     * (so init keeps PID 1), and nothing in the kernel is half-way through the process
     * table or the heap, so creating a thread from here is safe (the ACPI layer starts
     * acpid the same way). Until then hotplug events wait (usbd_work stays set). */
    if (!usbd_pid && !usbd_start_failed) {
        struct proc *p = proc_current();
        if (p && proc_pid(p) == 0) usb_start();
    }
}

void usb_poll(void) {
    if (!usb_active) return;
    static uint64_t tick;
    uint64_t f = irq_save();
    xhci_tick(++tick);
    hid_tick(usb_now_ms());
    irq_restore(f);
}

/* ---- command line ---- */
static int cmdline_word(const char *c, const char *key, char *out, size_t cap) {
    size_t kl = strlen(key);
    for (const char *s = c; s && *s; s++) {
        if ((s == c || s[-1] == ' ') && !strncmp(s, key, kl) && s[kl] == '=') {
            s += kl + 1;
            size_t n = 0;
            while (*s && *s != ' ' && n + 1 < cap) out[n++] = *s++;
            out[n] = 0;
            return 1;
        }
    }
    return 0;
}

static int has_opt(const char *list, const char *opt) {
    size_t n = strlen(opt);
    for (const char *s = list; *s; ) {
        if (!strncmp(s, opt, n) && (s[n] == 0 || s[n] == ',')) return 1;
        while (*s && *s != ',') s++;
        if (*s == ',') s++;
    }
    return 0;
}

void usb_init(const struct boot_info *bi) {
    const char *cl = bi && bi->cmdline ? bi->cmdline : "";
    char v[64] = "";
    int pref = 0;
    if (cmdline_word(cl, "usb", v, sizeof v)) {
        if (has_opt(v, "off")) {
            if (pci_find_class(0x0C, 0x03, 0x30, 0)) kprintf("usb: disabled on the command line (usb=off)\n");
            return;
        }
        if (has_opt(v, "poll")) pref = 1;
        else if (has_opt(v, "intx")) pref = 2;
        else if (has_opt(v, "msi")) pref = 3;
        else if (has_opt(v, "msix")) pref = 4;
        if (has_opt(v, "debug")) usb_debug = 1;
    }
    if (cmdline_word(cl, "usbkbd", v, sizeof v) && has_opt(v, "report")) usb_kbd_force_report = 1;

    if (!xhci_probe_all(pref)) return;                /* no controller: silent */
    usb_active = 1;
    if (!tick_hooked && sched_tick_hook_register(usb_tick) == 0) tick_hooked = 1;
    if (!tick_hooked) kprintf("usb: WARNING: no timer tick hook slot; polling relies on interrupts\n");

    /* Settle: enumerate everything that is plugged in (hubs included, recursively). Bounded:
     * 3 s, or as soon as no port has changed for 200 ms and no USB3 link is still training. */
    uint64_t start = usb_now_ms(), quiet = start;
    timer_sleep_ms(50);
    for (;;) {
        uint64_t f = irq_save();
        for (struct xhci *hc = usb_hcs; hc; hc = hc->next) xhci_process_events(hc);
        irq_restore(f);
        if (usb_now_ms() - start >= 15000) {
            /* Only a pathological device gets here (each enumeration step is bounded):
             * leave the rest to usbd rather than delay the boot any further. */
            kprintf("usb: still busy after 15 s, continuing the boot (usbd finishes later)\n");
            usbd_work = 1;
            break;
        }
        if (work_pending()) {
            usbd_work = 0;
            usb_do_work();
            quiet = usb_now_ms();
            continue;
        }
        int training = 0;
        for (struct xhci *hc = usb_hcs; hc; hc = hc->next)
            for (int p = 1; p <= hc->max_ports && !hc->dead; p++) {
                uint32_t sc = xhci_portsc(hc, p);
                if (hc->ports[p - 1].major >= 3 && ((sc >> 5) & 0xF) == 7) training = 1;   /* Polling */
            }
        uint64_t now = usb_now_ms();
        if (!training && now - quiet >= 200) break;
        if (now - start >= 3000) { kprintf("usb: settle time over (3 s), continuing\n"); break; }
        timer_sleep_ms(10);
    }
    int n = 0;
    for (struct xhci *hc = usb_hcs; hc; hc = hc->next)
        for (struct usb_device *d = hc->devices; d; d = d->next) if (d->configured) n++;
    kprintf("usb: %d device%s after %lu ms\n", n, n == 1 ? "" : "s", (unsigned long)(usb_now_ms() - start));
}

/* ---- k36_kinfo text ---- */
struct text { char *buf; size_t len, cap; int oom; };

static void tput(struct text *t, const char *s, size_t n) {
    if (t->oom) return;
    if (t->len + n + 1 > t->cap) {
        size_t nc = t->cap ? t->cap * 2 : 4096;
        while (nc < t->len + n + 1) nc *= 2;
        char *nb = kmalloc(nc);
        if (!nb) { t->oom = 1; return; }
        if (t->buf) { memcpy(nb, t->buf, t->len); kfree(t->buf); }
        t->buf = nb;
        t->cap = nc;
    }
    memcpy(t->buf + t->len, s, n);
    t->len += n;
    t->buf[t->len] = 0;
}

static void tprintf(struct text *t, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void tprintf(struct text *t, const char *fmt, ...) {
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    int n = kvsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n >= sizeof line) n = sizeof line - 1;
    tput(t, line, (size_t)n);
}

static void thex(struct text *t, const uint8_t *p, size_t n) {
    static const char hx[] = "0123456789abcdef";
    char b[64];
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        b[k++] = hx[p[i] >> 4];
        b[k++] = hx[p[i] & 15];
        if (k == sizeof b) { tput(t, b, k); k = 0; }
    }
    tput(t, b, k);
}

static void tword(struct text *t, const char *s) {   /* one column: no spaces, '-' if empty */
    if (!s || !*s) { tput(t, "-", 1); return; }
    for (; *s; s++) tput(t, *s == ' ' ? "_" : s, 1);
}

static void kinfo_devices(struct text *t) {
    tprintf(t, "# BUS ADDR PORT SPEED ID CLASS DRIVER SERIAL NAME\n");
    for (struct xhci *hc = usb_hcs; hc; hc = hc->next) {
        int n2 = 0, n3 = 0;
        for (int p = 0; p < hc->max_ports; p++) { if (hc->ports[p].major >= 3) n3++; else n2++; }
        const struct pci_device *pd = hc->pci;
        tprintf(t, "%d 0 - - %04x:%04x 09.00.%02x xhci %02x:%02x.%x xHCI %x.%02x root hub, %d USB2 + %d USB3 ports, "
                "%d slots, interrupts %s%s\n", hc->bus, pd->vendor_id, pd->device_id, n3 ? 3 : 1, pd->bus,
                pd->dev, pd->func, hc->version >> 8, hc->version & 0xFF, n2, n3, hc->max_slots,
                hc->irq_mode ? hc->irq_mode : "-", hc->dead ? " (FAILED)" : "");
        /* Oldest first: the list is newest first. */
        struct usb_device *list[128];
        int n = 0;
        for (struct usb_device *d = hc->devices; d && n < 128; d = d->next)
            if (d->configured && !d->gone) list[n++] = d;
        for (int i = n - 1; i >= 0; i--) {
            struct usb_device *d = list[i];
            const char *port = strchr(d->path, '-');
            int cls = d->ddesc[4], sub = d->ddesc[5], proto = d->ddesc[6];
            if (cls == 0 && d->nintf) { cls = d->intf[0].cls; sub = d->intf[0].sub; proto = d->intf[0].proto; }
            tprintf(t, "%d %u %s %s %04x:%04x %02x.%02x.%02x ", hc->bus, d->address, port ? port + 1 : d->path,
                    usb_speed_name(d->speed), usb_vid(d), usb_pid(d), cls, sub, proto);
            int any = 0;
            for (int k = 0; k < d->nintf; k++) {
                if (!d->intf[k].driver) continue;
                if (any) tput(t, ",", 1);
                tword(t, d->intf[k].driver->name);
                any = 1;
            }
            if (!any) tput(t, "-", 1);
            tput(t, " ", 1);
            tword(t, d->serial);
            tprintf(t, " %s%s%s\n", d->manufacturer, d->manufacturer[0] && d->product[0] ? " " : "",
                    d->manufacturer[0] || d->product[0] ? d->product : "-");
        }
    }
}

static void kinfo_descs(struct text *t) {
    tprintf(t, "# BUS ADDR KIND INDEX DATA\n");
    for (struct xhci *hc = usb_hcs; hc; hc = hc->next) {
        for (struct usb_device *d = hc->devices; d; d = d->next) {
            if (!d->configured || d->gone) continue;
            tprintf(t, "%d %u device 0 ", hc->bus, d->address);
            thex(t, d->ddesc, 18);
            tprintf(t, "\n%d %u config %u ", hc->bus, d->address, d->cfg_len >= 6 ? d->cfg[5] : 0);
            thex(t, d->cfg, d->cfg_len);
            tput(t, "\n", 1);
            const char *s[3] = { d->manufacturer, d->product, d->serial };
            for (int k = 0; k < 3; k++)
                if (d->ddesc[14 + k] && s[k][0]) tprintf(t, "%d %u string %u %s\n", hc->bus, d->address, d->ddesc[14 + k], s[k]);
        }
    }
}

char *usb_kinfo_text(int what, size_t *len) {
    if (!usb_active) return NULL;
    if (!usbd_pid && proc_current()) usb_start();     /* integrator forgot usb_start(): start now */
    struct text t = { 0, 0, 0, 0 };
    if (what == K36_KINFO_USB) kinfo_devices(&t);
    else if (what == K36_KINFO_USB_DESC) kinfo_descs(&t);
    else return NULL;
    if (what == K36_KINFO_USB) {
        int slots = 0;
        for (struct xhci *hc = usb_hcs; hc; hc = hc->next)
            for (int i = 1; i <= hc->max_slots && i < 256; i++) slots += hc->slots[i] != NULL;
        tprintf(&t, "# dma_pages %ld devices %d usbd %d slots %d\n", usb_dma_pages, live_devices, usbd_pid, slots);
    }
    if (t.oom) { kfree(t.buf); return NULL; }
    *len = t.len;
    return t.buf;
}
