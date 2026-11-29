/* Hub class driver (USB 2.0 chapter 11, USB 3.2 chapter 10) for external USB 2.0 and
 * USB 3.x hubs. The root hub is the xHCI controller's own ports (xhci.c / core.c).
 *
 * A hub has one interrupt IN endpoint, the "status change endpoint": it completes with a
 * bitmap (bit 0 = the hub itself, bit n = port n) whenever something changed. The completion
 * runs in interrupt context and only records the bitmap and wakes usbd; usbd then asks the
 * hub about each port (GET_STATUS), acknowledges the change bits (CLEAR_FEATURE C_PORT_*),
 * removes what was unplugged, and debounces/resets/enumerates what was plugged in, exactly
 * as for a root port. The status transfer is re-armed after that.
 *
 * xHCI specifics (6.2.2, 4.5.2): the hub's slot context must say Hub = 1, its number of
 * ports, and for high-speed hubs the TT think time and whether it has one transaction
 * translator per port (multi-TT); USB3 hubs must be told their depth (SET_HUB_DEPTH) since
 * they route by the route string. Devices behind hubs are addressed with a route string:
 * 4 bits (the port, max 15) per hub tier, at most 5 tiers. */
#include "usb_internal.h"
#include <kernel/io.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/string.h>

#define HUB_MAX_PORTS 31

/* port features (USB 2.0 table 11-17, USB 3.2 table 10-10) */
#define PORT_RESET 4
#define PORT_POWER 8
#define C_PORT_CONNECTION 16
#define C_PORT_ENABLE 17
#define C_PORT_SUSPEND 18
#define C_PORT_OVER_CURRENT 19
#define C_PORT_RESET 20
#define C_PORT_LINK_STATE 25
#define C_PORT_CONFIG_ERROR 26
#define C_BH_PORT_RESET 29
#define C_HUB_LOCAL_POWER 0
#define C_HUB_OVER_CURRENT 1
#define HUB_REQ_SET_HUB_DEPTH 12

/* wPortStatus / wPortChange bits */
#define PS_CONNECTION (1u << 0)
#define PS_ENABLE (1u << 1)
#define PS_OVER_CURRENT (1u << 3)
#define PS_RESET (1u << 4)
#define PS_LOW_SPEED (1u << 9)
#define PS_HIGH_SPEED (1u << 10)
#define PC_CONNECTION (1u << 0)
#define PC_ENABLE (1u << 1)
#define PC_SUSPEND (1u << 2)
#define PC_OVER_CURRENT (1u << 3)
#define PC_RESET (1u << 4)
#define PC_BH_RESET (1u << 5)
#define PC_LINK_STATE (1u << 6)
#define PC_CONFIG_ERROR (1u << 7)

struct usb_hub {
    struct usb_device *dev;
    struct usb_interface *intf;
    int nports, ss, dci;
    uint16_t chars;
    struct usb_device *child[HUB_MAX_PORTS + 1];
    uint32_t failed;                 /* ports we gave up on until re-plugged */
    struct usb_xfer status;
    struct usb_dma buf;
    volatile uint32_t pending;       /* change bitmap reported, not yet handled */
    volatile int status_active, status_error;
    int recoveries;                  /* hub_recover calls: bounded */
};

static int port_feature(struct usb_device *d, int set, int feature, int port) {
    return usb_control(d, USB_RT_CLASS | USB_RT_OTHER, set ? USB_REQ_SET_FEATURE : USB_REQ_CLEAR_FEATURE,
                       (uint16_t)feature, (uint16_t)port, NULL, 0, 1000);
}

static int port_status(struct usb_device *d, int port, uint16_t *st, uint16_t *ch) {
    uint8_t b[4];
    int r = usb_control(d, USB_RT_IN | USB_RT_CLASS | USB_RT_OTHER, USB_REQ_GET_STATUS, 0,
                        (uint16_t)port, b, 4, 1000);
    if (r < 4) return r < 0 ? r : USB_EIO;
    *st = (uint16_t)(b[0] | b[1] << 8);
    *ch = (uint16_t)(b[2] | b[3] << 8);
    return 0;
}

/* Acknowledge every change bit reported in ch. */
static void ack_changes(struct usb_hub *h, int port, uint16_t ch) {
    static const struct { uint16_t bit; uint8_t feature; } map[] = {
        { PC_CONNECTION, C_PORT_CONNECTION }, { PC_ENABLE, C_PORT_ENABLE }, { PC_SUSPEND, C_PORT_SUSPEND },
        { PC_OVER_CURRENT, C_PORT_OVER_CURRENT }, { PC_RESET, C_PORT_RESET }, { PC_BH_RESET, C_BH_PORT_RESET },
        { PC_LINK_STATE, C_PORT_LINK_STATE }, { PC_CONFIG_ERROR, C_PORT_CONFIG_ERROR },
    };
    for (unsigned i = 0; i < sizeof map / sizeof map[0]; i++) {
        if (!(ch & map[i].bit)) continue;
        if (!h->ss && map[i].bit > PC_RESET) continue;             /* USB3-only changes */
        if (h->ss && (map[i].bit == PC_ENABLE || map[i].bit == PC_SUSPEND)) continue;
        port_feature(h->dev, 0, map[i].feature, port);
    }
}

static void status_done(struct usb_xfer *x) {      /* interrupt context */
    struct usb_hub *h = x->ctx;
    h->status_active = 0;
    if (x->status == 0) {
        const uint8_t *b = h->buf.virt;
        uint32_t bits = 0;
        for (uint32_t i = 0; i < x->actual && i < 4; i++) bits |= (uint32_t)b[i] << (8 * i);
        h->pending |= bits;
        usb_wake_usbd();
    } else if (x->status != USB_ENODEV && x->status != USB_ESHUTDOWN) {
        h->status_error = 1;
        h->intf->needs_recover = 1;
        usb_wake_usbd();
    }
}

static void arm_status(struct usb_hub *h) {
    if (h->status_active || h->status_error || h->dev->gone) return;
    struct usb_xfer *x = &h->status;
    memset(x, 0, sizeof *x);
    x->dev = h->dev;
    x->dci = (uint8_t)h->dci;
    x->dir_in = 1;
    x->buf = h->buf.virt;
    x->buf_phys = h->buf.phys;
    /* Ask for a whole packet: a hub may send more bytes than its port count needs, and
     * a transfer shorter than the packet would end in babble. */
    uint32_t mps = h->dev->ep[h->dci].maxp & 0x7FF, need = (uint32_t)(h->nports + 8) / 8;
    x->len = mps > need ? (mps > 64 ? 64 : mps) : need;
    x->complete = status_done;
    x->ctx = h;
    h->status_active = 1;
    int r = xhci_submit(x);
    if (r) {
        h->status_active = 0;
        if (r != USB_ENODEV && r != USB_ESHUTDOWN) {
            /* Not re-armed: hub_has_work() must not see an idle status endpoint again, or
             * usbd would retry for ever. hub_recover() tries again, a bounded number of times. */
            kprintf("usb %s: hub status endpoint: %s\n", h->dev->path, usb_err_name(r));
            h->status_error = 1;
            h->intf->needs_recover = 1;
        }
    }
}

static int reset_port(struct usb_hub *h, int port, int *speed) {
    uint16_t st = 0, ch = 0;
    int r = port_feature(h->dev, 1, PORT_RESET, port);
    if (r < 0) return r;
    int done = 0;
    for (int i = 0; i < 50 && !done; i++) {                   /* 500 ms (USB 2.0 7.1.7.5: 10-20 ms) */
        usb_sleep_ms(10);
        if ((r = port_status(h->dev, port, &st, &ch)) != 0) return r;
        if (!(st & PS_CONNECTION)) return USB_ENODEV;
        if ((ch & (PC_RESET | PC_BH_RESET)) && !(st & PS_RESET)) done = 1;
    }
    ack_changes(h, port, ch & (uint16_t)(PC_RESET | PC_BH_RESET | PC_ENABLE | PC_LINK_STATE));
    if (!done || !(st & PS_ENABLE)) {
        kprintf("usb %s: port %d: reset %s (status %04x)\n", h->dev->path, port,
                done ? "left the port disabled" : "timed out", st);
        return USB_EIO;
    }
    if (h->ss) *speed = USB_SPEED_SUPER;
    else if (st & PS_LOW_SPEED) *speed = USB_SPEED_LOW;
    else if (st & PS_HIGH_SPEED) *speed = USB_SPEED_HIGH;
    else *speed = USB_SPEED_FULL;
    return 0;
}

static void handle_port(struct usb_hub *h, int port) {
    struct usb_device *hd = h->dev;
    uint16_t st, ch;
    if (hd->gone || port_status(hd, port, &st, &ch)) return;
    ack_changes(h, port, ch);
    if (ch & PC_OVER_CURRENT)
        kprintf("usb %s: port %d: over-current %s\n", hd->path, port, (st & PS_OVER_CURRENT) ? "!" : "cleared");
    struct usb_device *c = h->child[port];
    int connected = (st & PS_CONNECTION) != 0;
    if (c && (c->gone || !connected || (ch & PC_CONNECTION))) { usb_disconnect(c); c = NULL; }
    if (!connected) { h->failed &= ~(1u << port); return; }
    if (c || (h->failed & (1u << port)) || hd->gone) return;
    /* Debounce (USB 2.0 7.1.7.3). */
    usb_sleep_ms(100);
    if (port_status(hd, port, &st, &ch)) return;
    if (ch & PC_CONNECTION) {
        ack_changes(h, port, PC_CONNECTION);
        h->pending |= 1u << port;                              /* bounced: look again */
        return;
    }
    if (!(st & PS_CONNECTION)) return;
    for (int attempt = 0; attempt < 2 && !hd->gone; attempt++) {
        int speed = 0;
        if (reset_port(h, port, &speed)) break;
        usb_sleep_ms(10);                                      /* TRSTRCY */
        if (usb_new_device(hd->hc, hd, port, speed, speed)) return;
        if (hd->gone || port_status(hd, port, &st, &ch) || !(st & PS_CONNECTION) || (ch & PC_CONNECTION)) return;
    }
    if (!hd->gone) {
        h->failed |= 1u << port;
        kprintf("usb %s.%d: giving up on this device until it is re-plugged\n", hd->path, port);
    }
}

static void handle_hub_status(struct usb_hub *h) {
    uint8_t b[4];
    int r = usb_control(h->dev, USB_RT_IN | USB_RT_CLASS | USB_RT_DEV, USB_REQ_GET_STATUS, 0, 0, b, 4, 1000);
    if (r < 4) return;
    uint16_t st = (uint16_t)(b[0] | b[1] << 8), ch = (uint16_t)(b[2] | b[3] << 8);
    if (ch & 1) usb_control(h->dev, USB_RT_CLASS | USB_RT_DEV, USB_REQ_CLEAR_FEATURE, C_HUB_LOCAL_POWER, 0, NULL, 0, 1000);
    if (ch & 2) {
        usb_control(h->dev, USB_RT_CLASS | USB_RT_DEV, USB_REQ_CLEAR_FEATURE, C_HUB_OVER_CURRENT, 0, NULL, 0, 1000);
        kprintf("usb %s: hub over-current %s\n", h->dev->path, (st & 2) ? "!" : "cleared");
    }
}

int hub_has_work(struct usb_device *hub) {
    struct usb_hub *h = hub->hub;
    return h && !hub->gone && (h->pending || (!h->status_active && !h->status_error));
}

void hub_work(struct usb_device *hub) {
    struct usb_hub *h = hub->hub;
    if (!h) return;
    uint64_t f = irq_save();
    uint32_t bits = h->pending;
    h->pending = 0;
    irq_restore(f);
    if (bits & 1) handle_hub_status(h);
    for (int p = 1; p <= h->nports && !hub->gone; p++)
        if (bits & (1u << p)) handle_port(h, p);
    if (hub->hub == h && !hub->gone) arm_status(h);
}

int hub_port_changed_pending(struct usb_device *hub, int port) {
    struct usb_hub *h = hub->hub;
    return h && port >= 1 && port <= HUB_MAX_PORTS && (h->pending & (1u << port));
}

int hub_port_still_connected(struct usb_device *hub, int port) {
    uint16_t st, ch;
    if (hub->gone) return 0;
    if (port_status(hub, port, &st, &ch)) return -1;
    return (st & PS_CONNECTION) && !(ch & PC_CONNECTION);
}

void hub_set_child(struct usb_device *hub, int port, struct usb_device *child, struct usb_device *expect) {
    struct usb_hub *h = hub->hub;
    if (!h || port < 1 || port > HUB_MAX_PORTS) return;
    uint64_t f = irq_save();
    if (child || h->child[port] == expect) h->child[port] = child;
    irq_restore(f);
}

void hub_remove_children(struct usb_device *hub) {
    struct usb_hub *h = hub->hub;
    if (!h) return;
    for (int p = 1; p <= HUB_MAX_PORTS; p++)
        if (h->child[p]) usb_disconnect(h->child[p]);
}

static int hub_probe(struct usb_interface *in) {
    struct usb_device *d = in->dev;
    if (d->hubs_above >= 5) {
        /* Route strings have 5 tiers (xHCI 8.9); USB 2.0 4.1.1 allows 5 hubs in a chain. */
        kprintf("usb %s: hub nested too deep (tier limit), not used\n", d->path);
        return -1;
    }
    const struct usb_ep_info *ep = NULL;
    for (int i = 0; i < in->nep; i++)
        if ((in->ep[i].attr & 3) == USB_EP_INTR && (in->ep[i].addr & 0x80)) ep = &in->ep[i];
    if (!ep) return -1;
    int ss = d->speed >= USB_SPEED_SUPER;
    uint8_t desc[71];
    memset(desc, 0, sizeof desc);
    int r = usb_control(d, USB_RT_IN | USB_RT_CLASS | USB_RT_DEV, USB_REQ_GET_DESCRIPTOR,
                        (uint16_t)((ss ? USB_DT_SS_HUB : USB_DT_HUB) << 8), 0, desc, ss ? 12 : 71, 5000);
    if (r < 7) { kprintf("usb %s: no hub descriptor (%s)\n", d->path, usb_err_name(r < 0 ? r : USB_EIO)); return -1; }
    int nports = desc[2];
    if (nports > HUB_MAX_PORTS) {
        kprintf("usb %s: hub has %d ports, only %d used\n", d->path, nports, HUB_MAX_PORTS);
        nports = HUB_MAX_PORTS;
    }
    uint16_t chars = (uint16_t)(desc[3] | desc[4] << 8);
    int pwr_ms = desc[5] * 2;
    int ttt = 0, mtt = 0;
    if (d->speed == USB_SPEED_HIGH) {
        ttt = (chars >> 5) & 3;                      /* 8/16/24/32 FS bit times */
        /* Multi-TT hubs come up in single-TT mode; alternate setting 1 switches (11.23.1). */
        if (d->ddesc[6] == 2 && in->nalt > 1 &&
            usb_control(d, USB_RT_STD | USB_RT_INTF, USB_REQ_SET_INTERFACE, 1, in->num, NULL, 0, 5000) >= 0)
            mtt = 1;
    }
    if (ss) {
        /* USB 3.2 10.16.2.9: hub depth = hubs between it and the root port. */
        r = usb_control(d, USB_RT_CLASS | USB_RT_DEV, HUB_REQ_SET_HUB_DEPTH, d->hubs_above, 0, NULL, 0, 5000);
        if (r < 0) kprintf("usb %s: SET_HUB_DEPTH failed (%s)\n", d->path, usb_err_name(r));
    }
    if ((r = xhci_update_hub(d, nports, ttt, mtt)) != 0) {
        kprintf("usb %s: cannot tell the controller about the hub\n", d->path);
        return -1;
    }
    struct usb_hub *h = kzalloc(sizeof *h);
    if (!h) return -1;
    if (usb_dma_alloc(d->hc, &h->buf, 1)) { kfree(h); return -1; }
    h->dev = d;
    h->intf = in;
    h->nports = nports;
    h->ss = ss;
    h->chars = chars;
    h->dci = usb_ep_dci(ep->addr);
    in->drvdata = h;
    d->hub = h;
    d->mtt = (uint8_t)mtt;
    kprintf("usb %s: %s hub, %d ports%s%s\n", d->path, ss ? "USB 3" : d->speed == USB_SPEED_HIGH ? "USB 2.0 high-speed" : "full-speed",
            nports, d->speed == USB_SPEED_HIGH ? (mtt ? ", multi-TT" : ", single TT") : "",
            (chars & 3) == 0 ? ", ganged power" : "");
    for (int p = 1; p <= nports; p++) port_feature(d, 1, PORT_POWER, p);
    /* bPwrOn2PwrGood, at least 100 ms so devices have their power (USB 2.0 11.23.2.1). */
    usb_sleep_ms((uint64_t)(pwr_ms > 100 ? pwr_ms : 100));
    /* Every port is looked at by usbd (hub_work), not recursively from here. */
    h->pending = ((nports >= 31 ? 0xFFFFFFFFu : (2u << nports) - 1)) & ~1u;
    usb_wake_usbd();
    return 0;
}

static void hub_disconnect(struct usb_interface *in) {
    struct usb_hub *h = in->drvdata;
    if (!h) return;
    struct usb_device *d = in->dev;
    hub_remove_children(d);
    d->hub = NULL;
    usb_dma_free(&h->buf);
    kfree(h);
}

/* The status endpoint stalled or failed: clear it, re-arm, and look at every port. */
static void hub_recover(struct usb_interface *in) {
    struct usb_hub *h = in->drvdata;
    if (!h || in->dev->gone) return;
    if (++h->recoveries > 20) {
        if (h->recoveries == 21)
            kprintf("usb %s: hub status endpoint keeps failing: hub ignored until re-plugged\n", in->dev->path);
        return;                                            /* status_error stays set */
    }
    kprintf("usb %s: hub status endpoint error, resetting it\n", in->dev->path);
    usb_clear_halt(in->dev, h->dci);
    h->status_error = 0;
    h->pending |= ((h->nports >= 31 ? 0xFFFFFFFFu : (2u << h->nports) - 1)) & ~1u;
    usb_wake_usbd();
}

static const struct usb_device_id hub_ids[] = { { 0, 0, 0x09, -1, -1 }, USB_ID_END };
const struct usb_driver usb_hub_driver = {
    .name = "hub", .ids = hub_ids, .probe = hub_probe, .disconnect = hub_disconnect, .recover = hub_recover,
};
