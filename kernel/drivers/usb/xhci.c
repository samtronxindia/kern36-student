/* xHCI host controller driver (eXtensible Host Controller Interface 1.2, Intel, May 2019).
 * Section numbers below refer to that specification unless stated otherwise.
 *
 * The controller is driven entirely through memory it reads and writes by DMA:
 *   - the Device Context Base Address Array (DCBAA): per slot, the device's output context
 *     (what the controller thinks of the device and each endpoint);
 *   - the Command Ring: we put command TRBs (Enable Slot, Address Device, ...) on it and ring
 *     doorbell 0;
 *   - one Transfer Ring per endpoint: we put transfer TRBs on it and ring the slot's doorbell
 *     with the endpoint's Device Context Index (DCI);
 *   - the Event Ring (interrupter 0): the controller writes completion events and port
 *     status changes; we consume them in xhci_process_events.
 * A ring is an array of 16-byte TRBs; ownership is decided by the Cycle bit (4.9.2): the
 * producer writes TRBs with its current cycle state, the consumer takes TRBs whose cycle bit
 * matches its own. A Link TRB at the end of each transfer/command ring points back to the
 * start and toggles the cycle (4.11.5.1); the event ring wraps by itself (ERST, 4.9.4).
 *
 * Simplifications that keep the code small and the corner cases few:
 *   - every endpoint has at most ONE outstanding transfer (ep->cur), so a 256-TRB ring can
 *     never fill and every event is matched against that one transfer;
 *   - a bulk/interrupt transfer is a single Normal TRB (buffers <= 64 KiB that do not cross a
 *     64 KiB boundary, 6.4.1); a control transfer is Setup + optional Data + Status TRBs;
 *   - no isochronous, no streams, one interrupter, one event ring segment. */
#include "usb_internal.h"
#include <kernel/core.h>
#include <kernel/io.h>
#include <kernel/irq.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/storage.h>
#include <kernel/string.h>
#include <kernel/timer.h>

/* Provided by the ACPI engineer's <kernel/acpi_irq.h> once ACPICA can evaluate _PRT. Used
 * only if linked in (weak), never required. */
extern int irq_register_pci(const struct pci_device *d, irq_handler_t h, void *ctx)
    __attribute__((weak));
extern int irq_unregister_pci(const struct pci_device *d, irq_handler_t h, void *ctx)
    __attribute__((weak));

/* ---- registers (5.3 capability, 5.4 operational, 5.5 runtime, 5.6 doorbells) ---- */
#define CAP_CAPLENGTH 0x00
#define CAP_HCIVERSION 0x02
#define CAP_HCSPARAMS1 0x04
#define CAP_HCSPARAMS2 0x08
#define CAP_HCSPARAMS3 0x0C
#define CAP_HCCPARAMS1 0x10
#define CAP_DBOFF 0x14
#define CAP_RTSOFF 0x18
#define CAP_HCCPARAMS2 0x1C

#define OP_USBCMD 0x00
#define OP_USBSTS 0x04
#define OP_PAGESIZE 0x08
#define OP_DNCTRL 0x14
#define OP_CRCR 0x18
#define OP_DCBAAP 0x30
#define OP_CONFIG 0x38
#define OP_PORTSC(n) (0x400 + 0x10 * ((n) - 1))

#define CMD_RS (1u << 0)
#define CMD_HCRST (1u << 1)
#define CMD_INTE (1u << 2)
#define CMD_HSEE (1u << 3)

#define STS_HCH (1u << 0)
#define STS_HSE (1u << 2)
#define STS_EINT (1u << 3)
#define STS_PCD (1u << 4)
#define STS_CNR (1u << 11)
#define STS_HCE (1u << 12)

#define CRCR_RCS (1u << 0)
#define CRCR_CA (1u << 2)
#define CRCR_CRR (1u << 3)

/* PORTSC (5.4.8). Change bits are RW1C; PED is RW1C too (writing 1 DISABLES the port), so
 * every write starts from the preserved RW bits only (PP, PIC, wake enables). */
#define PORT_CCS (1u << 0)
#define PORT_PED (1u << 1)
#define PORT_OCA (1u << 3)
#define PORT_PR (1u << 4)
#define PORT_PLS(x) (((x) >> 5) & 0xF)
#define PORT_PP (1u << 9)
#define PORT_SPEED(x) (((x) >> 10) & 0xF)
#define PORT_CSC (1u << 17)
#define PORT_PEC (1u << 18)
#define PORT_WRC (1u << 19)
#define PORT_OCC (1u << 20)
#define PORT_PRC (1u << 21)
#define PORT_PLC (1u << 22)
#define PORT_CEC (1u << 23)
#define PORT_WPR (1u << 31)
#define PORT_PRESERVE ((1u << 9) | (3u << 14) | (7u << 25))
#define PORT_CHANGES (PORT_CSC | PORT_PEC | PORT_WRC | PORT_OCC | PORT_PRC | PORT_PLC | PORT_CEC)
#define PLS_INACTIVE 6
#define PLS_COMPLIANCE 10

/* interrupter register set 0 (5.5.2) */
#define IR_IMAN 0x00
#define IR_IMOD 0x04
#define IR_ERSTSZ 0x08
#define IR_ERSTBA 0x10
#define IR_ERDP 0x18
#define IMAN_IP (1u << 0)
#define IMAN_IE (1u << 1)
#define ERDP_EHB (1u << 3)

/* ---- TRBs (6.4) ---- */
#define TRB_TYPE(t) ((uint32_t)(t) << 10)
#define TRB_GET_TYPE(d3) (((d3) >> 10) & 0x3F)
#define TRB_NORMAL 1
#define TRB_SETUP 2
#define TRB_DATA 3
#define TRB_STATUS 4
#define TRB_LINK 6
#define TRB_ENABLE_SLOT 9
#define TRB_DISABLE_SLOT 10
#define TRB_ADDRESS_DEVICE 11
#define TRB_CONFIGURE_EP 12
#define TRB_EVALUATE_CTX 13
#define TRB_RESET_EP 14
#define TRB_STOP_EP 15
#define TRB_SET_TR_DEQ 16
#define TRB_NOOP_CMD 23
#define TRB_EV_TRANSFER 32
#define TRB_EV_COMMAND 33
#define TRB_EV_PORT 34
#define TRB_EV_HC 37
#define TRB_TC (1u << 1)        /* Link: toggle cycle */
#define TRB_ISP (1u << 2)       /* interrupt on short packet */
#define TRB_IOC (1u << 5)
#define TRB_IDT (1u << 6)       /* immediate data (the setup packet) */
#define TRB_DIR_IN (1u << 16)

/* completion codes (6.4.5) */
#define CC_SUCCESS 1
#define CC_DATA_BUFFER 2
#define CC_BABBLE 3
#define CC_TRANSACTION 4
#define CC_TRB 5
#define CC_STALL 6
#define CC_SHORT_PACKET 13
#define CC_CONTEXT_STATE 19
#define CC_EVENT_RING_FULL 21
#define CC_CMD_RING_STOPPED 24
#define CC_CMD_ABORTED 25
#define CC_STOPPED 26
#define CC_STOPPED_LEN_INVALID 27
#define CC_STOPPED_SHORT 28

/* endpoint context states and types (6.2.3) */
#define EP_STATE_DISABLED 0
#define EP_STATE_RUNNING 1
#define EP_STATE_HALTED 2
#define EP_STATE_STOPPED 3
#define EP_STATE_ERROR 4
#define EPT_ISOC_OUT 1
#define EPT_BULK_OUT 2
#define EPT_INTR_OUT 3
#define EPT_CONTROL 4
#define EPT_ISOC_IN 5
#define EPT_BULK_IN 6
#define EPT_INTR_IN 7

#define CMD_TIMEOUT_MS 5000

struct xhci *usb_hcs;

static inline void barrier(void) { __asm__ volatile("" ::: "memory"); }

/* ---- register access ---- */
static inline uint32_t cap_rd(struct xhci *hc, uint32_t off) { return mmio_read32(hc->mmio + off); }
static inline uint32_t op_rd(struct xhci *hc, uint32_t off) { return mmio_read32(hc->op + off); }
static inline void op_wr(struct xhci *hc, uint32_t off, uint32_t v) { mmio_write32(hc->op + off, v); }
/* 64-bit registers are written as two dwords, low first: controllers without 64-bit MMIO
 * support accept that, and every controller must (5.1). */
static void op_wr64(struct xhci *hc, uint32_t off, uint64_t v) {
    mmio_write32(hc->op + off, (uint32_t)v);
    mmio_write32(hc->op + off + 4, (uint32_t)(v >> 32));
}
static inline uint32_t ir_rd(struct xhci *hc, uint32_t off) { return mmio_read32(hc->rt + 0x20 + off); }
static inline void ir_wr(struct xhci *hc, uint32_t off, uint32_t v) { mmio_write32(hc->rt + 0x20 + off, v); }
static void ir_wr64(struct xhci *hc, uint32_t off, uint64_t v) {
    mmio_write32(hc->rt + 0x20 + off, (uint32_t)v);
    mmio_write32(hc->rt + 0x20 + off + 4, (uint32_t)(v >> 32));
}
static inline void doorbell(struct xhci *hc, int slot, uint32_t target) {
    barrier();
    mmio_write32(&hc->db[slot], target);
}

uint32_t xhci_portsc(struct xhci *hc, int port) { return op_rd(hc, OP_PORTSC(port)); }
static void portsc_wr(struct xhci *hc, int port, uint32_t v) { op_wr(hc, OP_PORTSC(port), v); }

/* Bounded wait for (reg & mask) == want, polling every ~10 us. */
static int wait_op(struct xhci *hc, uint32_t off, uint32_t mask, uint32_t want, uint64_t ms) {
    struct storage_deadline dl;
    storage_deadline_start(&dl, ms);
    for (;;) {
        uint32_t v = op_rd(hc, off);
        if (v == 0xFFFFFFFFu) return USB_ENODEV;     /* the device fell off the bus */
        if ((v & mask) == want) return 0;
        if (storage_deadline_expired(&dl)) break;
        timer_udelay(9);
    }
    return (op_rd(hc, off) & mask) == want ? 0 : USB_ETIMEDOUT;
}

/* ---- rings ---- */
int xhci_ring_alloc(struct xhci *hc, struct xhci_ring *r) {
    if (usb_dma_alloc(hc, &r->mem, 1)) return USB_ENOMEM;
    r->trbs = r->mem.virt;
    r->enq = 0;
    r->cycle = 1;
    struct trb *link = &r->trbs[XHCI_RING_TRBS - 1];
    link->d[0] = (uint32_t)r->mem.phys;
    link->d[1] = (uint32_t)(r->mem.phys >> 32);
    link->d[2] = 0;
    link->d[3] = TRB_TYPE(TRB_LINK) | TRB_TC;       /* cycle 0: not yet the controller's */
    return 0;
}

void xhci_ring_free(struct xhci_ring *r) {
    usb_dma_free(&r->mem);
    r->trbs = NULL;
}

static inline uint64_t ring_phys(const struct xhci_ring *r, uint32_t i) { return r->mem.phys + (uint64_t)i * 16; }

/* Write one TRB at the enqueue pointer and advance (through the Link TRB if needed).
 * defer: write it with the wrong cycle bit; the caller flips it once the whole TD is on the
 * ring, so the controller never sees half a TD (what Linux does too). Interrupts off. */
static uint32_t ring_put(struct xhci_ring *r, uint32_t d0, uint32_t d1, uint32_t d2, uint32_t d3, int defer) {
    uint32_t i = r->enq;
    struct trb *t = &r->trbs[i];
    t->d[0] = d0;
    t->d[1] = d1;
    t->d[2] = d2;
    barrier();
    t->d[3] = (d3 & ~1u) | (defer ? !r->cycle : r->cycle);
    if (++r->enq == XHCI_RING_TRBS - 1) {
        struct trb *link = &r->trbs[XHCI_RING_TRBS - 1];
        barrier();
        link->d[3] = (link->d[3] & ~1u) | r->cycle;
        r->cycle ^= 1;
        r->enq = 0;
    }
    return i;
}

/* ---- contexts (6.2). Input context: [0] Input Control, [1] Slot, [1 + dci] endpoints;
 * output (device) context: [0] Slot, [dci] endpoints. Each csz (32 or 64) bytes. ---- */
static inline uint32_t *in_ctx(struct usb_device *d, int i) {
    return (uint32_t *)((uint8_t *)d->ctx_in.virt + i * d->hc->csz);
}
static inline uint32_t *out_ctx(struct usb_device *d, int i) {
    return (uint32_t *)((uint8_t *)d->ctx_out.virt + i * d->hc->csz);
}

int xhci_ep_state(struct usb_device *d, int dci) {
    if (!d->ctx_out.virt) return EP_STATE_DISABLED;
    return (int)(*(volatile uint32_t *)out_ctx(d, dci) & 7);
}

/* Interval, burst and Max ESIT Payload of an endpoint context (6.2.3.6, 4.14.2; the same
 * computations as Linux xhci_get_endpoint_interval and friends). */
static void ep_fill(struct usb_device *d, struct usb_ep *ep, uint32_t *c) {
    int type = ep->attr & 3, in = (ep->addr & 0x80) != 0;
    uint32_t mps = ep->maxp & 0x7FF, burst = 0, interval = 0, esit = 0, avg, xt;
    if (ep->dci == 1) { type = USB_EP_CONTROL; mps = ep->maxp; }
    if (d->speed >= USB_SPEED_SUPER) burst = ep->ss_burst;
    else if (d->speed == USB_SPEED_HIGH && (type == USB_EP_INTR || type == USB_EP_ISOC))
        burst = (ep->maxp >> 11) & 3;                 /* additional transactions per microframe */
    if (type == USB_EP_INTR || type == USB_EP_ISOC) {
        uint32_t b = ep->interval;
        if (d->speed >= USB_SPEED_HIGH) {             /* 2^(bInterval-1) microframes */
            if (b < 1) b = 1;
            if (b > 16) b = 16;
            interval = b - 1;
        } else if (type == USB_EP_ISOC) {             /* FS isoch: 2^(bInterval-1) frames */
            if (b < 1) b = 1;
            if (b > 16) b = 16;
            interval = b - 1 + 3;
        } else {                                      /* LS/FS interrupt: bInterval frames */
            uint32_t uf = (b ? b : 1) * 8, x = 0;
            while ((1u << (x + 1)) <= uf) x++;
            interval = x < 3 ? 3 : x > 10 ? 10 : x;
        }
        esit = (d->speed >= USB_SPEED_SUPER && ep->ss_bpi) ? ep->ss_bpi : mps * (burst + 1);
        avg = esit ? esit : 1;
    } else {
        avg = type == USB_EP_CONTROL ? 8 : 3072;      /* 4.14.1.1 suggested values */
    }
    switch (type) {
    case USB_EP_CONTROL: xt = EPT_CONTROL; break;
    case USB_EP_ISOC: xt = in ? EPT_ISOC_IN : EPT_ISOC_OUT; break;
    case USB_EP_BULK: xt = in ? EPT_BULK_IN : EPT_BULK_OUT; break;
    default: xt = in ? EPT_INTR_IN : EPT_INTR_OUT; break;
    }
    c[0] = (interval << 16) | ((esit >> 16) << 24);
    c[1] = (3u << 1) | (xt << 3) | (burst << 8) | (mps << 16);   /* CErr = 3 */
    uint64_t deq = ring_phys(&ep->ring, ep->ring.enq) | ep->ring.cycle;
    c[2] = (uint32_t)deq;
    c[3] = (uint32_t)(deq >> 32);
    c[4] = (avg & 0xFFFF) | ((esit & 0xFFFF) << 16);
}

/* ---- events ---- */
static int cc_to_status(uint32_t cc) {
    switch (cc) {
    case CC_SUCCESS: case CC_SHORT_PACKET: return 0;
    case CC_STALL: return USB_ESTALL;
    case CC_BABBLE: return USB_EOVERFLOW;
    case CC_TRANSACTION: return USB_EPROTO;
    default: return USB_EIO;
    }
}

static void complete_xfer(struct usb_ep *ep, struct usb_xfer *x, int status) {
    ep->cur = NULL;
    x->status = status;
    barrier();
    x->done = 1;
    if (x->complete) x->complete(x);
}

static void ev_transfer(struct xhci *hc, const struct trb *e) {
    uint64_t ptr = e->d[0] | (uint64_t)e->d[1] << 32;
    uint32_t cc = e->d[2] >> 24, rem = e->d[2] & 0xFFFFFF;
    int slot = (int)(e->d[3] >> 24), dci = (int)((e->d[3] >> 16) & 0x1F);
    if (e->d[3] & (1u << 2)) return;                  /* Event Data: we never queue any */
    struct usb_device *d = hc->slots[slot];
    if (!d || dci < 1) return;
    struct usb_ep *ep = &d->ep[dci];
    struct usb_xfer *x = ep->cur;
    if (!x) return;                                   /* late event for an aborted transfer */
    if (cc == CC_STOPPED || cc == CC_STOPPED_LEN_INVALID || cc == CC_STOPPED_SHORT)
        return;                                       /* our own Stop Endpoint: the waiter handles it */
    if (ptr != x->trb_first && ptr != x->trb_data && ptr != x->trb_last) return;  /* stale */
    x->cc = cc;
    if (ptr != x->trb_last) {
        /* Setup or Data stage of a control transfer (no IOC there): a short data stage
         * reports here with ISP, then the Status stage completes the transfer. */
        if (cc == CC_SHORT_PACKET && ptr == x->trb_data) {
            x->actual = rem <= x->len ? x->len - rem : 0;
            x->short_seen = 1;
            return;
        }
        if (cc == CC_SUCCESS) return;
        x->actual = 0;                                /* error: the endpoint halted mid-TD */
        complete_xfer(ep, x, cc_to_status(cc));
        return;
    }
    if (x->control) {
        if (!x->short_seen) x->actual = x->len;
    } else {
        x->actual = rem <= x->len ? x->len - rem : 0;
    }
    complete_xfer(ep, x, cc_to_status(cc));
}

static void ev_command(struct xhci *hc, const struct trb *e) {
    uint64_t ptr = e->d[0] | (uint64_t)e->d[1] << 32;
    if (ptr < hc->cmd.mem.phys || ptr >= hc->cmd.mem.phys + 4096) return;
    struct xhci_cmd_wait *w = &hc->cmds[(ptr - hc->cmd.mem.phys) / 16];
    w->cc = e->d[2] >> 24;
    w->slot = e->d[3] >> 24;
    barrier();
    w->done = 1;
}

/* Port Status Change Event (6.4.2.3). Acknowledge the change bits right away: the
 * controller generates a new event only once all of them are clear (4.19.2, PSCEG). A connect
 * change (or the port being disabled) means the device that was there is gone, even if
 * something is connected again by now: fail its transfers immediately, usbd re-enumerates. */
static void ev_port(struct xhci *hc, const struct trb *e) {
    int port = (int)(e->d[0] >> 24);
    if (port < 1 || port > hc->max_ports) return;
    struct xhci_port *p = &hc->ports[port - 1];
    uint32_t sc = xhci_portsc(hc, port);
    if (sc == 0xFFFFFFFFu) return;
    uint32_t ack = sc & (p->resetting ? (PORT_CHANGES & ~(PORT_PRC | PORT_WRC | PORT_PEC)) : PORT_CHANGES);
    if (ack) portsc_wr(hc, port, (sc & PORT_PRESERVE) | ack);
    if (p->dev && !p->dev->gone && !p->resetting &&
        ((sc & PORT_CSC) || !(sc & PORT_CCS) || !(sc & PORT_PED)))
        usb_mark_gone(p->dev);
    p->changed = 1;
    usb_wake_usbd();
}

/* The controller stopped working (HSE/HCE, or its registers read all ones: removed). Stop it,
 * fail everything; usbd logs it and tears the devices down. Interrupts disabled. */
static void xhci_fail(struct xhci *hc, int why) {
    if (hc->dead) return;
    hc->dead = why ? why : 1;
    hc->running = 0;
    uint32_t cmd = op_rd(hc, OP_USBCMD);
    if (cmd != 0xFFFFFFFFu) op_wr(hc, OP_USBCMD, cmd & ~(CMD_RS | CMD_INTE));
    for (struct usb_device *d = hc->devices; d; d = d->next) usb_mark_gone(d);
    for (int i = 0; i < XHCI_RING_TRBS; i++) hc->cmds[i].done = 1;
    usb_wake_usbd();
}

static void check_health(struct xhci *hc) {
    uint32_t sts = op_rd(hc, OP_USBSTS);
    if (sts == 0xFFFFFFFFu) xhci_fail(hc, 3);
    else if (sts & STS_HSE) { hc->hse = 1; xhci_fail(hc, 1); }
    else if (sts & STS_HCE) xhci_fail(hc, 2);
}

void xhci_process_events(struct xhci *hc) {
    if (!hc->running) return;
    uint32_t n = 0;
    for (;;) {
        const struct trb *e = &hc->ev[hc->ev_deq];
        uint32_t d3 = *(const volatile uint32_t *)&e->d[3];
        if ((d3 & 1) != hc->ev_cycle) break;
        barrier();
        switch (TRB_GET_TYPE(d3)) {
        case TRB_EV_TRANSFER: ev_transfer(hc, e); break;
        case TRB_EV_COMMAND: ev_command(hc, e); break;
        case TRB_EV_PORT: ev_port(hc, e); break;
        case TRB_EV_HC:
            /* Event Ring Full (we were too slow): events were lost; waiters time out and
             * recover. Anything else here is a controller problem. */
            if ((e->d[2] >> 24) != CC_EVENT_RING_FULL) check_health(hc);
            break;
        default: break;                               /* MFINDEX wrap, device notification */
        }
        if (++hc->ev_deq == XHCI_RING_TRBS) {
            hc->ev_deq = 0;
            hc->ev_cycle ^= 1;
        }
        if (++n >= 4 * XHCI_RING_TRBS || !hc->running) break;
    }
    if (n && hc->running) {
        hc->events += n;
        ir_wr64(hc, IR_ERDP, (hc->evring.phys + (uint64_t)hc->ev_deq * 16) | ERDP_EHB);
    }
}

static void xhci_irq(struct interrupt_frame *f, void *ctx) {
    (void)f;
    struct xhci *hc = ctx;
    if (!hc->running) return;
    uint32_t sts = op_rd(hc, OP_USBSTS);
    if (sts == 0xFFFFFFFFu) { xhci_fail(hc, 3); return; }
    uint32_t iman = ir_rd(hc, IR_IMAN);
    if (!(sts & (STS_EINT | STS_HSE | STS_HCE)) && !(iman & IMAN_IP)) return;  /* shared INTx */
    op_wr(hc, OP_USBSTS, STS_EINT);                   /* RW1C */
    ir_wr(hc, IR_IMAN, IMAN_IE | IMAN_IP);            /* IP is RW1C, keep IE */
    hc->irqs++;
    if (sts & (STS_HSE | STS_HCE)) { check_health(hc); return; }
    xhci_process_events(hc);
}

/* Called from the timer tick (core.c): the polling mode, and a safety net otherwise. */
void xhci_tick(uint64_t tick) {
    for (struct xhci *hc = usb_hcs; hc; hc = hc->next) {
        if (!hc->running) continue;
        xhci_process_events(hc);
        if ((tick & 127) == 0 && hc->running) check_health(hc);
    }
}

/* ---- commands ---- */
static int cmd_wait(struct xhci *hc, uint32_t idx, uint32_t *cc, uint32_t *slot, uint64_t ms) {
    struct storage_deadline dl;
    storage_deadline_start(&dl, ms);
    for (;;) {
        uint64_t f = irq_save();
        xhci_process_events(hc);
        irq_restore(f);
        if (hc->cmds[idx].done) break;
        if (hc->dead) return USB_ESHUTDOWN;
        if (storage_deadline_expired(&dl)) {
            /* 4.6.1.2: abort the command ring; the stuck command completes with Command
             * Aborted, then a Command Ring Stopped event. */
            kprintf("xhci: bus %d: command (TRB type %u) timed out, aborting it\n", hc->bus,
                    TRB_GET_TYPE(hc->cmd.trbs[idx].d[3]));
            op_wr64(hc, OP_CRCR, CRCR_CA);
            if (wait_op(hc, OP_CRCR, CRCR_CRR, 0, 5000)) {
                kprintf("xhci: bus %d: command ring does not stop: giving up on the controller\n", hc->bus);
                f = irq_save();
                xhci_fail(hc, 4);
                irq_restore(f);
                return USB_ESHUTDOWN;
            }
            f = irq_save();
            xhci_process_events(hc);
            irq_restore(f);
            return USB_ETIMEDOUT;
        }
    }
    if (hc->dead) return USB_ESHUTDOWN;
    if (cc) *cc = hc->cmds[idx].cc;
    if (slot) *slot = hc->cmds[idx].slot;
    return 0;
}

/* Run one command synchronously. Returns 0 with *cc = the completion code, or USB_E*. */
static int cmd_run(struct xhci *hc, uint64_t ptr, uint32_t d2, uint32_t d3, uint32_t *cc, uint32_t *slot) {
    uint64_t f = irq_save();
    if (hc->dead || !hc->running) { irq_restore(f); return USB_ESHUTDOWN; }
    uint32_t idx = hc->cmd.enq;
    hc->cmds[idx].done = 0;
    ring_put(&hc->cmd, (uint32_t)ptr, (uint32_t)(ptr >> 32), d2, d3, 0);
    doorbell(hc, 0, 0);
    irq_restore(f);
    return cmd_wait(hc, idx, cc, slot, CMD_TIMEOUT_MS);
}

static int cmd_simple(struct xhci *hc, uint64_t ptr, uint32_t d3, const char *what, int quiet_cc) {
    uint32_t cc = 0;
    int r = cmd_run(hc, ptr, 0, d3, &cc, NULL);
    if (r) return r;
    if (cc == CC_SUCCESS) return 0;
    if ((int)cc != quiet_cc) kprintf("xhci: bus %d: %s failed, completion code %u\n", hc->bus, what, cc);
    return -(1000 + (int)cc);
}

int xhci_enable_slot(struct xhci *hc) {
    uint32_t cc = 0, slot = 0;
    int r = cmd_run(hc, 0, 0, TRB_TYPE(TRB_ENABLE_SLOT), &cc, &slot);
    if (r) return r;
    if (cc != CC_SUCCESS || slot == 0 || (int)slot > hc->max_slots) {
        kprintf("xhci: bus %d: Enable Slot failed (code %u)%s\n", hc->bus, cc,
                cc == 9 ? ": no free device slots" : "");
        return USB_EIO;
    }
    return (int)slot;
}

int xhci_disable_slot(struct xhci *hc, int slot) {
    return cmd_simple(hc, 0, TRB_TYPE(TRB_DISABLE_SLOT) | (uint32_t)slot << 24, "Disable Slot", -1);
}

int xhci_address_device(struct usb_device *d) {
    memset(d->ctx_in.virt, 0, PAGE_SIZE);
    in_ctx(d, 0)[1] = 3;                              /* add Slot and EP0 */
    uint32_t *s = in_ctx(d, 1);
    s[0] = (d->route & 0xFFFFF) | ((uint32_t)d->psiv << 20) | (1u << 27);   /* 1 context entry */
    s[1] = (uint32_t)d->root_port << 16;
    if (d->tt_slot) {
        /* LS/FS device behind a high-speed hub: which TT does the split transactions, and
         * (MTT) whether that hub has one TT per port (6.2.2). */
        s[2] = d->tt_slot | ((uint32_t)d->tt_port << 8);
        if (d->tt_mtt) s[0] |= 1u << 25;
    }
    ep_fill(d, &d->ep[1], in_ctx(d, 2));
    /* BSR = 0: the controller sends SET_ADDRESS itself. No BSR=1 two-step (some real
     * controllers misbehave with it); the 8-byte descriptor read afterwards finds EP0's
     * real max packet size (USB 2.0 9.6.1, 5.5.3). */
    int r = cmd_simple(d->hc, d->ctx_in.phys, TRB_TYPE(TRB_ADDRESS_DEVICE) | (uint32_t)d->slot << 24,
                       "Address Device", -1);
    if (r == 0) d->address = (uint8_t)(out_ctx(d, 0)[3] & 0xFF);
    return r;
}

int xhci_set_ep0_maxp(struct usb_device *d, uint16_t maxp) {
    d->ep[1].maxp = maxp;
    memset(d->ctx_in.virt, 0, PAGE_SIZE);
    in_ctx(d, 0)[1] = 2;                              /* evaluate EP0 */
    memcpy(in_ctx(d, 1), out_ctx(d, 0), 16);
    ep_fill(d, &d->ep[1], in_ctx(d, 2));
    return cmd_simple(d->hc, d->ctx_in.phys, TRB_TYPE(TRB_EVALUATE_CTX) | (uint32_t)d->slot << 24,
                      "Evaluate Context", -1);
}

/* Configure Endpoint (4.6.6) with every enabled endpoint 2..31 added. */
int xhci_configure_eps(struct usb_device *d) {
    memset(d->ctx_in.virt, 0, PAGE_SIZE);
    uint32_t add = 1, maxdci = 1;
    for (int dci = 2; dci < 32; dci++) {
        struct usb_ep *ep = &d->ep[dci];
        if (!ep->enabled) continue;
        add |= 1u << dci;
        maxdci = (uint32_t)dci;
        ep_fill(d, ep, in_ctx(d, dci + 1));
    }
    in_ctx(d, 0)[1] = add;
    uint32_t *s = in_ctx(d, 1);
    memcpy(s, out_ctx(d, 0), 12);
    s[0] = (s[0] & ~(0x1Fu << 27)) | (maxdci << 27);
    return cmd_simple(d->hc, d->ctx_in.phys, TRB_TYPE(TRB_CONFIGURE_EP) | (uint32_t)d->slot << 24,
                      "Configure Endpoint", -1);
}

/* Hub fields of the slot context (6.2.2): Hub, MTT, Number of Ports, TT Think Time. xHCI
 * 1.0+ takes them through Configure Endpoint with only the Slot Context flag (what Linux
 * does); 0.96 controllers through Evaluate Context. */
int xhci_update_hub(struct usb_device *d, int nports, int ttt, int mtt) {
    memset(d->ctx_in.virt, 0, PAGE_SIZE);
    in_ctx(d, 0)[1] = 1;
    uint32_t *s = in_ctx(d, 1);
    memcpy(s, out_ctx(d, 0), 12);
    s[0] |= 1u << 26;
    if (mtt) s[0] |= 1u << 25;
    s[1] = (s[1] & 0x00FFFFFFu) | ((uint32_t)nports << 24);
    s[2] = (s[2] & ~(3u << 16)) | ((uint32_t)(ttt & 3) << 16);
    uint32_t type = d->hc->version >= 0x100 ? TRB_CONFIGURE_EP : TRB_EVALUATE_CTX;
    return cmd_simple(d->hc, d->ctx_in.phys, TRB_TYPE(type) | (uint32_t)d->slot << 24,
                      "hub slot update", -1);
}

static int stop_ep(struct usb_device *d, int dci) {
    return cmd_simple(d->hc, 0, TRB_TYPE(TRB_STOP_EP) | (uint32_t)dci << 16 | (uint32_t)d->slot << 24,
                      "Stop Endpoint", CC_CONTEXT_STATE);
}
static int reset_ep(struct usb_device *d, int dci) {
    return cmd_simple(d->hc, 0, TRB_TYPE(TRB_RESET_EP) | (uint32_t)dci << 16 | (uint32_t)d->slot << 24,
                      "Reset Endpoint", CC_CONTEXT_STATE);
}
/* Move the controller's dequeue pointer to our enqueue pointer: everything queued and not
 * completed is skipped (4.6.10). The endpoint must be Stopped or Error. */
static int set_deq(struct usb_device *d, int dci) {
    struct usb_ep *ep = &d->ep[dci];
    struct xhci_ring *r = &ep->ring;
    uint64_t f = irq_save();
    uint64_t ptr = ring_phys(r, r->enq) | r->cycle;
    /* A transfer queued on the halted/stopped endpoint before this point (an LED update
     * submitted from interrupt context while EP0 was being recovered, for example) is
     * skipped too: fail it now, or it would stay "outstanding" for ever. */
    if (ep->cur) complete_xfer(ep, ep->cur, USB_EIO);
    irq_restore(f);
    int rc = cmd_simple(d->hc, ptr, TRB_TYPE(TRB_SET_TR_DEQ) | (uint32_t)dci << 16 | (uint32_t)d->slot << 24,
                        "Set TR Dequeue Pointer", -1);
    /* One submitted while the command ran is after the new dequeue pointer; its doorbell
     * may have been ignored (endpoint halted): ring it again (harmless if running). */
    f = irq_save();
    if (ep->cur && !d->gone && !d->hc->dead) doorbell(d->hc, d->slot, (uint32_t)dci);
    irq_restore(f);
    return rc;
}

/* After a transfer error: a Halted endpoint (stall, babble, transaction error) needs Reset
 * Endpoint, which also resets the host's data toggle, then the failed TD is skipped
 * (4.6.8, 4.8.3). Non-control endpoints also need CLEAR_FEATURE(ENDPOINT_HALT) on the
 * device: that is usb_clear_halt's job. */
int xhci_ep_recover(struct usb_device *d, int dci) {
    if (d->gone || d->hc->dead) return USB_ENODEV;
    int st = xhci_ep_state(d, dci), r = 0;
    if (st == EP_STATE_HALTED) {
        r = reset_ep(d, dci);
        if (r == -(1000 + CC_CONTEXT_STATE)) r = 0;
        if (r) return r;
        st = xhci_ep_state(d, dci);
    }
    if (st == EP_STATE_STOPPED || st == EP_STATE_ERROR) r = set_deq(d, dci);
    return r;
}

/* Re-initialise an endpoint (Stop, then Configure Endpoint dropping and adding it): clean
 * state and data toggle 0, matching a device that just got CLEAR_FEATURE(HALT) or a
 * Bulk-Only reset. Linux's xhci_endpoint_reset does the same. */
int xhci_ep_reinit(struct usb_device *d, int dci) {
    if (d->gone || d->hc->dead) return USB_ENODEV;
    int st = xhci_ep_state(d, dci);
    if (st == EP_STATE_RUNNING) stop_ep(d, dci);
    if (xhci_ep_state(d, dci) == EP_STATE_HALTED) reset_ep(d, dci);
    uint64_t f = irq_save();
    if (d->ep[dci].cur) complete_xfer(&d->ep[dci], d->ep[dci].cur, USB_EIO);
    irq_restore(f);
    memset(d->ctx_in.virt, 0, PAGE_SIZE);
    in_ctx(d, 0)[0] = 1u << dci;                      /* drop */
    in_ctx(d, 0)[1] = 1u | (1u << dci);               /* add slot + ep */
    memcpy(in_ctx(d, 1), out_ctx(d, 0), 12);
    in_ctx(d, 1)[3] = 0;
    ep_fill(d, &d->ep[dci], in_ctx(d, dci + 1));
    return cmd_simple(d->hc, d->ctx_in.phys, TRB_TYPE(TRB_CONFIGURE_EP) | (uint32_t)d->slot << 24,
                      "Configure Endpoint (endpoint reset)", -1);
}

/* ---- transfers ---- */
int xhci_submit(struct usb_xfer *x) {
    struct usb_device *d = x->dev;
    struct xhci *hc = d->hc;
    struct usb_ep *ep = &d->ep[x->dci];
    uint64_t f = irq_save();
    int r = 0;
    if (hc->dead || !hc->running) r = USB_ESHUTDOWN;
    else if (d->gone) r = USB_ENODEV;
    else if (!ep->enabled || !ep->ring.trbs) r = USB_EINVAL;
    else if (ep->cur) r = USB_EBUSY;
    else if (x->len > 65536 || (x->len && ((x->buf_phys ^ (x->buf_phys + x->len - 1)) >> 16)))
        r = USB_EINVAL;                               /* one TRB: <= 64 KiB, no 64 KiB crossing */
    if (r) { irq_restore(f); return r; }
    x->done = 0;
    x->status = 0;
    x->actual = 0;
    x->cc = 0;
    x->short_seen = 0;
    struct xhci_ring *ring = &ep->ring;
    uint32_t first = ring->enq, first_cycle = ring->cycle, i;
    if (x->control) {
        /* 4.11.2.2: Setup Stage TRB with the 8-byte packet as immediate data; TRT tells the
         * controller which data stage follows (6.4.1.2.1). */
        uint32_t s[2];
        memcpy(s, &x->setup, 8);
        uint32_t trt = x->len ? (x->dir_in ? 3u : 2u) : 0u;
        ring_put(ring, s[0], s[1], 8, TRB_TYPE(TRB_SETUP) | TRB_IDT | (trt << 16), 1);
        x->trb_data = 0;
        if (x->len) {
            i = ring_put(ring, (uint32_t)x->buf_phys, (uint32_t)(x->buf_phys >> 32), x->len,
                         TRB_TYPE(TRB_DATA) | TRB_ISP | (x->dir_in ? TRB_DIR_IN : 0), 0);
            x->trb_data = ring_phys(ring, i);
        }
        /* Status stage goes the other way: IN unless the data stage was IN. */
        int st_in = !(x->len && x->dir_in);
        i = ring_put(ring, 0, 0, 0, TRB_TYPE(TRB_STATUS) | TRB_IOC | (st_in ? TRB_DIR_IN : 0), 0);
        x->trb_last = ring_phys(ring, i);
    } else {
        i = ring_put(ring, (uint32_t)x->buf_phys, (uint32_t)(x->buf_phys >> 32), x->len,
                     TRB_TYPE(TRB_NORMAL) | TRB_ISP | TRB_IOC, 1);
        x->trb_data = x->trb_last = ring_phys(ring, i);
    }
    x->trb_first = ring_phys(ring, first);
    barrier();
    ring->trbs[first].d[3] = (ring->trbs[first].d[3] & ~1u) | first_cycle;   /* hand over */
    ep->cur = x;
    doorbell(hc, d->slot, x->dci);
    irq_restore(f);
    return 0;
}

/* Fail every outstanding transfer of d (unplugged or controller dead). Interrupts off. */
void xhci_fail_xfers(struct usb_device *d, int status) {
    for (int dci = 1; dci < 32; dci++) {
        struct usb_ep *ep = &d->ep[dci];
        if (ep->cur) complete_xfer(ep, ep->cur, status);
    }
}

/* A transfer did not complete in time: stop the endpoint (4.6.9), fail the transfer, and
 * skip its TD so the endpoint can be used again. */
static void abort_xfer(struct usb_xfer *x) {
    struct usb_device *d = x->dev;
    if (d->gone || d->hc->dead) return;
    kprintf("usb %s: transfer on endpoint 0x%02x timed out, aborting it\n", d->path,
            x->dci == 1 ? 0 : d->ep[x->dci].addr);
    int r = stop_ep(d, x->dci);
    if (r == -(1000 + CC_CONTEXT_STATE) && xhci_ep_state(d, x->dci) == EP_STATE_HALTED)
        reset_ep(d, x->dci);
    uint64_t f = irq_save();
    xhci_process_events(d->hc);
    if (!x->done && d->ep[x->dci].cur == x) complete_xfer(&d->ep[x->dci], x, USB_ETIMEDOUT);
    irq_restore(f);
    int st = xhci_ep_state(d, x->dci);
    if (st == EP_STATE_STOPPED || st == EP_STATE_ERROR) set_deq(d, x->dci);
}

/* Abort an asynchronous transfer that is still outstanding (usbd context). It completes
 * (callback included) with -ETIMEDOUT. */
void xhci_cancel(struct usb_xfer *x) {
    uint64_t f = irq_save();
    int pending = !x->done && x->dev->ep[x->dci].cur == x;
    irq_restore(f);
    if (!pending) return;
    abort_xfer(x);
    f = irq_save();
    if (!x->done && x->dev->ep[x->dci].cur == x) complete_xfer(&x->dev->ep[x->dci], x, USB_ETIMEDOUT);
    irq_restore(f);
}

int xhci_wait(struct usb_xfer *x, uint64_t timeout_ms) {
    struct usb_device *d = x->dev;
    struct xhci *hc = d->hc;
    struct storage_deadline dl;
    storage_deadline_start(&dl, timeout_ms);
    uint64_t next_check = usb_now_ms() + 100;
    for (;;) {
        uint64_t f = irq_save();
        xhci_process_events(hc);
        irq_restore(f);
        if (x->done) break;
        if (hc->dead || d->gone) {
            f = irq_save();
            if (!x->done && d->ep[x->dci].cur == x) complete_xfer(&d->ep[x->dci], x, hc->dead ? USB_ESHUTDOWN : USB_ENODEV);
            irq_restore(f);
            break;
        }
        /* A device behind a hub that was unplugged: nothing completes (the hub reports the
         * change on its interrupt endpoint, which only usbd processes). Look every 100 ms. */
        if (d->parent && usb_now_ms() >= next_check) {
            next_check = usb_now_ms() + 100;
            if (usb_presence_check(d)) continue;
        }
        if (storage_deadline_expired(&dl)) {
            abort_xfer(x);
            if (!x->done) {                           /* controller dead / device gone meanwhile */
                f = irq_save();
                if (!x->done && d->ep[x->dci].cur == x) complete_xfer(&d->ep[x->dci], x, USB_ETIMEDOUT);
                irq_restore(f);
            }
            break;
        }
    }
    return x->status;
}

/* ---- root ports ---- */
int xhci_port_connected(struct xhci *hc, int port) {
    uint32_t sc = xhci_portsc(hc, port);
    return sc != 0xFFFFFFFFu && (sc & PORT_CCS);
}

void xhci_port_ack(struct xhci *hc, int port) {
    uint32_t sc = xhci_portsc(hc, port);
    if (sc != 0xFFFFFFFFu && (sc & PORT_CHANGES)) portsc_wr(hc, port, (sc & PORT_PRESERVE) | (sc & PORT_CHANGES));
}

/* Protocol Speed ID -> USB_SPEED_*, through the port's PSI table if it has one (7.2.2.1). */
static int psiv_to_speed(struct xhci *hc, int port, int psiv) {
    struct xhci_port *p = &hc->ports[port - 1];
    for (int i = 0; i < p->psic && i < 15; i++) {
        uint32_t psi = p->psi[i];
        if ((int)(psi & 0xF) != psiv) continue;
        uint64_t m = psi >> 16, e = (psi >> 4) & 3;
        uint64_t bps = m * (e == 0 ? 1 : e == 1 ? 1000 : e == 2 ? 1000000 : 1000000000ULL);
        if (bps <= 1500000) return USB_SPEED_LOW;
        if (bps <= 12000000) return USB_SPEED_FULL;
        if (bps <= 480000000) return USB_SPEED_HIGH;
        if (bps <= 5000000000ULL) return USB_SPEED_SUPER;
        return USB_SPEED_SUPERPLUS;
    }
    if (psiv >= 1 && psiv <= 4) return psiv;
    return psiv > 4 ? USB_SPEED_SUPERPLUS : 0;
}

/* Reset a root port (4.3.1): USB2 ports need it to become enabled; USB3 ports are enabled
 * by link training already, but get a hot reset like on Linux, with a warm reset as the
 * fallback (and first, if the link is stuck in Inactive/Compliance, 4.19.5.1). */
int xhci_port_reset(struct xhci *hc, int port, int *speed, int *psiv) {
    struct xhci_port *p = &hc->ports[port - 1];
    int usb3 = p->major >= 3;
    for (int attempt = 0; attempt < 3; attempt++) {
        uint32_t sc = xhci_portsc(hc, port);
        if (sc == 0xFFFFFFFFu) return USB_ESHUTDOWN;
        if (!(sc & PORT_CCS)) return USB_ENODEV;
        int warm = usb3 && (attempt > 0 || PORT_PLS(sc) == PLS_INACTIVE || PORT_PLS(sc) == PLS_COMPLIANCE);
        uint32_t done_bit = warm ? PORT_WRC : PORT_PRC;
        p->resetting = 1;
        portsc_wr(hc, port, (sc & PORT_PRESERVE) | (warm ? PORT_WPR : PORT_PR));
        uint64_t end = usb_now_ms() + (warm ? 800 : 500);
        int ok = 0;
        for (;;) {
            usb_sleep_ms(2);
            sc = xhci_portsc(hc, port);
            if (sc == 0xFFFFFFFFu || !(sc & PORT_CCS)) break;
            if ((sc & done_bit) && !(sc & PORT_PR)) { ok = 1; break; }
            if (usb_now_ms() > end) break;
        }
        /* Clear what the reset changed (not CSC: that belongs to the connect logic). */
        sc = xhci_portsc(hc, port);
        if (sc != 0xFFFFFFFFu)
            portsc_wr(hc, port, (sc & PORT_PRESERVE) | (sc & (PORT_PRC | PORT_WRC | PORT_PEC | PORT_PLC | PORT_CEC)));
        p->resetting = 0;
        if (sc == 0xFFFFFFFFu) return USB_ESHUTDOWN;
        if (!(sc & PORT_CCS)) return USB_ENODEV;
        if (ok && (sc & PORT_PED)) {
            int v = (int)PORT_SPEED(sc);
            *psiv = v;
            *speed = psiv_to_speed(hc, port, v);
            if (!*speed) { kprintf("xhci: bus %d port %d: unknown speed ID %d\n", hc->bus, port, v); return USB_EIO; }
            return 0;
        }
        kprintf("xhci: bus %d port %d: %s reset %s (PORTSC %08x)%s\n", hc->bus, port,
                warm ? "warm" : "port", ok ? "left the port disabled" : "timed out", sc,
                attempt < 2 ? ", retrying" : "");
        if (!usb3) usb_sleep_ms(50);
    }
    return USB_EIO;
}

/* ---- controller start-up ---- */
static uint8_t find_cap(const struct pci_device *d, uint8_t id) {
    if (!(pci_read16(d, 0x06) & (1u << 4))) return 0;
    uint8_t p = pci_read8(d, 0x34) & 0xFC;
    for (int guard = 0; p && guard < 48; guard++) {
        if (pci_read8(d, p) == id) return p;
        p = pci_read8(d, (uint16_t)(p + 1)) & 0xFC;
    }
    return 0;
}

/* USB Legacy Support capability (7.1): the firmware drives the controller (for its own
 * USB keyboard support) until we ask for it and it lets go. Bounded at 1 s like Linux; if
 * the BIOS never answers, take it anyway (logged) and disable its SMIs. */
static void bios_handoff(struct xhci *hc, uint32_t off) {
    volatile uint8_t *reg = hc->mmio + off;
    uint32_t v = mmio_read32((void *)reg);
    if (v & (1u << 16)) {
        kprintf("xhci: bus %d: firmware owns the controller, requesting hand-off\n", hc->bus);
        mmio_write32((void *)reg, v | (1u << 24));
        struct storage_deadline dl;
        storage_deadline_start(&dl, 1000);
        while ((mmio_read32((void *)reg) & (1u << 16)) && !storage_deadline_expired(&dl)) timer_udelay(99);
        if (mmio_read32((void *)reg) & (1u << 16)) {
            kprintf("xhci: bus %d: WARNING: firmware did not release the controller in 1 s; taking it\n", hc->bus);
            mmio_write32((void *)reg, (mmio_read32((void *)reg) & ~(1u << 16)) | (1u << 24));
        } else {
            kprintf("xhci: bus %d: firmware released the controller\n", hc->bus);
        }
    }
    /* USBLEGCTLSTS: disable every SMI source, clear the RW1C SMI status bits (7.1.2). */
    uint32_t c = mmio_read32((void *)(reg + 4));
    c &= ~((1u << 0) | (7u << 1) | (0xFFu << 5) | (7u << 13));
    c |= 7u << 29;
    mmio_write32((void *)(reg + 4), c);
}

/* Intel Panther Point .. Wildcat Point PCHs share ports between EHCI and xHCI and route them
 * to EHCI at power-on (Intel 7/8/9-series PCH datasheets, XUSB2PR/USB3_PSSEN). Linux
 * usb_enable_intel_xhci_ports does this switch; without it USB2 devices are invisible to xHCI. */
static void intel_port_routing(struct xhci *hc) {
    const struct pci_device *pd = hc->pci;
    static const uint16_t ids[] = { 0x1E31, 0x8C31, 0x9C31, 0x9CB1, 0x8CB1, 0x0F35 };
    if (pd->vendor_id != 0x8086) return;
    int match = 0;
    for (unsigned i = 0; i < sizeof ids / sizeof ids[0]; i++) if (pd->device_id == ids[i]) match = 1;
    if (!match) return;
    uint32_t usb3_mask = pci_read32(pd, 0xDC), usb2_mask = pci_read32(pd, 0xD4);
    pci_write32(pd, 0xD8, usb3_mask);                 /* USB3_PSSEN: SuperSpeed on */
    pci_write32(pd, 0xD0, usb2_mask);                 /* XUSB2PR: USB2 ports -> xHCI */
    kprintf("xhci: bus %d: Intel PCH port switch: USB3_PSSEN=%x XUSB2PR=%x (were routed to EHCI)\n",
            hc->bus, pci_read32(pd, 0xD8), pci_read32(pd, 0xD0));
}

static void parse_ext_caps(struct xhci *hc) {
    uint32_t off = (hc->hcc1 >> 16) << 2;
    int usb2[256], usb3[256], n2 = 0, n3 = 0;
    for (int guard = 0; off && guard < 64; guard++) {
        uint32_t v = mmio_read32(hc->mmio + off);
        uint32_t id = v & 0xFF, next = (v >> 8) & 0xFF;
        if (id == 1) {
            bios_handoff(hc, off);
        } else if (id == 2) {
            uint32_t d2 = mmio_read32(hc->mmio + off + 8);
            int major = (int)(v >> 24), minor = (int)((v >> 16) & 0xFF);
            int first = (int)(d2 & 0xFF), count = (int)((d2 >> 8) & 0xFF), psic = (int)(d2 >> 28);
            kprintf("xhci: bus %d: ports %d-%d: USB %d.%d\n", hc->bus, first, first + count - 1, major,
                    minor >> 4);
            for (int p = first; p < first + count && p <= hc->max_ports; p++) {
                if (p < 1) continue;
                struct xhci_port *xp = &hc->ports[p - 1];
                xp->major = (uint8_t)major;
                xp->minor = (uint8_t)minor;
                xp->psic = (uint8_t)psic;
                for (int i = 0; i < psic && i < 15; i++) xp->psi[i] = mmio_read32(hc->mmio + off + 16 + 4 * i);
                if (major >= 3) usb3[n3++] = p; else usb2[n2++] = p;
            }
        }
        off = next ? off + (next << 2) : 0;
    }
    /* Port pairing: one connector has a USB2 and a USB3 port. xHCI does not say which (ACPI
     * _PLD does); every controller seen numbers them in the same order within each
     * protocol range, so the k-th USB3 port is assumed to pair with the k-th USB2 port.
     * Only used in logs and lsusb. */
    for (int k = 0; k < n2 && k < n3; k++) {
        hc->ports[usb2[k] - 1].pair = (uint8_t)usb3[k];
        hc->ports[usb3[k] - 1].pair = (uint8_t)usb2[k];
    }
    for (int p = 1; p <= hc->max_ports; p++)
        if (!hc->ports[p - 1].major) hc->ports[p - 1].major = 2;   /* no capability: assume USB2 */
}

/* ---- interrupts ---- */
static int irq_selftest(struct xhci *hc) {
    /* Re-arm the interrupter now that MSI/MSI-X is set up: some implementations (QEMU's
     * among them) bind the message vector to the interrupter only when IMAN.IE is written
     * while MSI(-X) is enabled. */
    ir_wr(hc, IR_IMAN, IMAN_IP);
    ir_wr(hc, IR_IMAN, IMAN_IE | IMAN_IP);
    uint64_t before = hc->irqs;
    uint64_t f = irq_save();
    uint32_t idx = hc->cmd.enq;
    hc->cmds[idx].done = 0;
    ring_put(&hc->cmd, 0, 0, 0, TRB_TYPE(TRB_NOOP_CMD), 0);
    doorbell(hc, 0, 0);
    irq_restore(f);
    for (int i = 0; i < 100 && hc->irqs == before; i++) timer_sleep_ms(1);
    int fired = hc->irqs != before;
    uint32_t cc = 0;
    cmd_wait(hc, idx, &cc, NULL, 1000);
    return fired;
}

static void set_cmd_bits(struct xhci *hc, uint32_t set, uint32_t clear) {
    op_wr(hc, OP_USBCMD, (op_rd(hc, OP_USBCMD) | set) & ~clear);
}

/* MSI-X (PCI Local Bus 3.0, 6.8.2): table entry 0 -> our vector at the boot CPU. */
static int setup_msix(struct xhci *hc, uint64_t bar0, uint64_t bar0_size) {
    const struct pci_device *pd = hc->pci;
    uint8_t cap = find_cap(pd, 0x11);
    if (!cap) return -1;
    uint32_t apic = lapic_id();
    if (apic > 255) return -1;
    uint16_t ctl = pci_read16(pd, (uint16_t)(cap + 2));
    uint32_t tsize = (ctl & 0x7FFu) + 1, tbl = pci_read32(pd, (uint16_t)(cap + 4));
    uint32_t bir = tbl & 7, toff = tbl & ~7u;
    volatile uint32_t *t;
    if (bir == 0) {
        if (toff + 16ULL * tsize > bar0_size) return -1;
        t = (volatile uint32_t *)(hc->mmio + toff);
    } else {
        uint64_t sz; int is_mmio;
        uint64_t base = pci_bar(pd, (int)bir, &sz, &is_mmio);
        if (!base || !is_mmio) return -1;
        t = vmm_map_mmio(base + toff, 16 * tsize);
        if (!t) return -1;
    }
    (void)bar0;
    int vec = irq_alloc_vector(xhci_irq, hc);
    if (vec < 0) return -1;
    pci_write16(pd, (uint16_t)(cap + 2), (uint16_t)(ctl | 0x4000u));      /* function mask */
    pci_write16(pd, (uint16_t)(cap + 2), (uint16_t)(ctl | 0xC000u));      /* enable, masked */
    for (uint32_t i = 0; i < tsize; i++) t[4 * i + 3] = 1;                /* mask all */
    t[0] = 0xFEE00000u | (apic << 12);
    t[1] = 0;
    t[2] = (uint32_t)vec;
    t[3] = 0;                                                             /* unmask entry 0 */
    pci_write16(pd, (uint16_t)(cap + 2), (uint16_t)((ctl | 0x8000u) & ~0x4000u));
    pci_write16(pd, 0x04, (uint16_t)(pci_read16(pd, 0x04) | (1u << 10)));   /* INTx off */
    hc->irq_mode = "msi-x";
    if (irq_selftest(hc)) {
        kprintf("xhci: bus %d: MSI-X vector 0x%x -> APIC %u\n", hc->bus, vec, apic);
        return 0;
    }
    kprintf("xhci: bus %d: MSI-X vector 0x%x did not fire, falling back\n", hc->bus, vec);
    pci_write16(pd, (uint16_t)(cap + 2), (uint16_t)(ctl & ~0x8000u));
    pci_write16(pd, 0x04, (uint16_t)(pci_read16(pd, 0x04) & ~(1u << 10)));
    return -1;
}

static int setup_msi(struct xhci *hc) {
    const struct pci_device *pd = hc->pci;
    uint8_t cap = find_cap(pd, 0x05);
    if (!cap) return -1;
    uint32_t apic = lapic_id();
    if (apic > 255) return -1;
    int vec = irq_alloc_vector(xhci_irq, hc);
    if (vec < 0) return -1;
    uint16_t ctl = pci_read16(pd, (uint16_t)(cap + 2));
    int is64 = (ctl & (1u << 7)) != 0;
    pci_write32(pd, (uint16_t)(cap + 4), 0xFEE00000u | (apic << 12));
    if (is64) {
        pci_write32(pd, (uint16_t)(cap + 8), 0);
        pci_write16(pd, (uint16_t)(cap + 12), (uint16_t)vec);
    } else {
        pci_write16(pd, (uint16_t)(cap + 8), (uint16_t)vec);
    }
    ctl &= (uint16_t)~(7u << 4);                      /* one message */
    pci_write16(pd, (uint16_t)(cap + 2), (uint16_t)(ctl | 1));
    pci_write16(pd, 0x04, (uint16_t)(pci_read16(pd, 0x04) | (1u << 10)));
    hc->irq_mode = "msi";
    if (irq_selftest(hc)) {
        kprintf("xhci: bus %d: MSI vector 0x%x -> APIC %u\n", hc->bus, vec, apic);
        return 0;
    }
    kprintf("xhci: bus %d: MSI vector 0x%x did not fire, falling back\n", hc->bus, vec);
    pci_write16(pd, (uint16_t)(cap + 2), ctl);
    pci_write16(pd, 0x04, (uint16_t)(pci_read16(pd, 0x04) & ~(1u << 10)));
    return -1;
}

static int setup_intx(struct xhci *hc) {
    if (!irq_register_pci) return -1;
    pci_write16(hc->pci, 0x04, (uint16_t)(pci_read16(hc->pci, 0x04) & ~(1u << 10)));
    int vec = irq_register_pci(hc->pci, xhci_irq, hc);
    if (vec < 0) return -1;
    hc->irq_mode = "intx";
    if (irq_selftest(hc)) {
        kprintf("xhci: bus %d: INTx (pin %u) -> vector 0x%x\n", hc->bus, hc->pci->irq_pin, vec);
        return 0;
    }
    kprintf("xhci: bus %d: INTx did not fire, falling back to polling\n", hc->bus);
    if (irq_unregister_pci) irq_unregister_pci(hc->pci, xhci_irq, hc);
    return -1;
}

/* irq_pref: 0 auto, 1 poll, 2 intx, 3 msi, 4 msix (best first, falling back down to poll). */
static void setup_interrupts(struct xhci *hc, int pref, uint64_t bar0, uint64_t bar0_size) {
    if (pref == 1) goto poll;
    if ((pref == 0 || pref == 4) && setup_msix(hc, bar0, bar0_size) == 0) return;
    if ((pref == 0 || pref >= 3) && setup_msi(hc) == 0) return;
    if (setup_intx(hc) == 0) return;
poll:
    set_cmd_bits(hc, 0, CMD_INTE);
    ir_wr(hc, IR_IMAN, IMAN_IP);
    hc->irq_mode = "poll";
    kprintf("xhci: bus %d: no interrupt: polling from the timer tick\n", hc->bus);
}

static int xhci_start(const struct pci_device *pd, int bus, int pref) {
    uint64_t size = 0;
    int is_mmio = 0;
    uint64_t base = pci_bar(pd, 0, &size, &is_mmio);
    if (!base || !is_mmio || size < 0x1000) {
        kprintf("xhci: %02x:%02x.%x: BAR0 missing or not memory, skipped\n", pd->bus, pd->dev, pd->func);
        return -1;
    }
    /* PCI power management: D3hot -> D0 (PCI PM 1.2, 10 ms recovery). */
    uint8_t pm = find_cap(pd, 0x01);
    if (pm && (pci_read16(pd, (uint16_t)(pm + 4)) & 3)) {
        pci_write16(pd, (uint16_t)(pm + 4), (uint16_t)(pci_read16(pd, (uint16_t)(pm + 4)) & ~3u));
        timer_sleep_ms(10);
    }
    pci_write16(pd, 0x04, (uint16_t)(pci_read16(pd, 0x04) | 0x0006));   /* memory, bus master */

    struct xhci *hc = kzalloc(sizeof *hc);
    if (!hc) return -1;
    hc->pci = pd;
    hc->bus = bus;
    hc->mmio = vmm_map_mmio(base, (size_t)size);
    if (!hc->mmio || cap_rd(hc, 0) == 0xFFFFFFFFu) {
        kprintf("xhci: %02x:%02x.%x: registers unreadable, skipped\n", pd->bus, pd->dev, pd->func);
        kfree(hc);
        return -1;
    }
    uint32_t cap0 = cap_rd(hc, CAP_CAPLENGTH);
    hc->version = (uint16_t)(cap0 >> 16);
    hc->hcs1 = cap_rd(hc, CAP_HCSPARAMS1);
    hc->hcs2 = cap_rd(hc, CAP_HCSPARAMS2);
    hc->hcs3 = cap_rd(hc, CAP_HCSPARAMS3);
    hc->hcc1 = cap_rd(hc, CAP_HCCPARAMS1);
    hc->hcc2 = cap_rd(hc, CAP_HCCPARAMS2);
    hc->op = hc->mmio + (cap0 & 0xFF);
    hc->rt = hc->mmio + (cap_rd(hc, CAP_RTSOFF) & ~0x1Fu);
    hc->db = (uint32_t *)(hc->mmio + (cap_rd(hc, CAP_DBOFF) & ~0x3u));
    hc->max_slots = (int)(hc->hcs1 & 0xFF);
    hc->max_ports = (int)(hc->hcs1 >> 24);
    hc->csz = (hc->hcc1 & (1u << 2)) ? 64 : 32;
    hc->ac64 = (int)(hc->hcc1 & 1);
    hc->nscratch = (int)((((hc->hcs2 >> 21) & 0x1F) << 5) | (hc->hcs2 >> 27));
    const char *vn = pci_vendor_name(pd->vendor_id);
    kprintf("xhci: bus %d: %02x:%02x.%x %04x:%04x%s%s%s, xHCI %x.%02x, %d slots, %d ports, %d-byte contexts, "
            "%s addressing, %d scratchpad pages\n", bus, pd->bus, pd->dev, pd->func, pd->vendor_id,
            pd->device_id, vn ? " (" : "", vn ? vn : "", vn ? ")" : "", hc->version >> 8,
            hc->version & 0xFF, hc->max_slots, hc->max_ports, hc->csz, hc->ac64 ? "64-bit" : "32-bit",
            hc->nscratch);
    if (hc->max_ports < 1 || hc->max_slots < 1) goto fail;
    hc->ports = kzalloc(sizeof(struct xhci_port) * (size_t)hc->max_ports);
    if (!hc->ports) goto fail;
    parse_ext_caps(hc);
    intel_port_routing(hc);

    /* Halt (5.4.1: R/S=0, HCHalted within 16 ms), wait for Controller Not Ready to clear,
     * reset (HCRST self-clears; Intel needs a pause before the registers are read again). */
    if (!(op_rd(hc, OP_USBSTS) & STS_HCH)) {
        set_cmd_bits(hc, 0, CMD_RS | CMD_INTE);
        if (wait_op(hc, OP_USBSTS, STS_HCH, STS_HCH, 100))
            kprintf("xhci: bus %d: WARNING: controller did not halt\n", bus);
    }
    if (wait_op(hc, OP_USBSTS, STS_CNR, 0, 1000)) { kprintf("xhci: bus %d: controller not ready\n", bus); goto fail; }
    set_cmd_bits(hc, CMD_HCRST, 0);
    timer_udelay(1000);
    if (wait_op(hc, OP_USBCMD, CMD_HCRST, 0, 1000) || wait_op(hc, OP_USBSTS, STS_CNR, 0, 1000)) {
        kprintf("xhci: bus %d: reset did not complete\n", bus);
        goto fail;
    }
    if (!(op_rd(hc, OP_PAGESIZE) & 1)) {
        kprintf("xhci: bus %d: no 4 KiB page support (PAGESIZE %x), skipped\n", bus, op_rd(hc, OP_PAGESIZE));
        goto fail;
    }
    op_wr(hc, OP_CONFIG, (op_rd(hc, OP_CONFIG) & ~0xFFu) | (uint32_t)hc->max_slots);

    /* DCBAA (6.1): (MaxSlots + 1) pointers, 64-byte aligned; entry 0 = scratchpad array. */
    if (usb_dma_alloc(hc, &hc->dcbaa, 1)) goto fail;
    if (hc->nscratch) {
        /* Scratchpad buffers (4.20) are memory the controller keeps for itself: they MUST
         * be provided when asked for, or the controller fails in odd ways. */
        if (hc->nscratch > 512 || usb_dma_alloc(hc, &hc->scratch_arr, 1) ||
            usb_dma_alloc(hc, &hc->scratch, (uint32_t)hc->nscratch)) {
            kprintf("xhci: bus %d: cannot allocate %d scratchpad pages\n", bus, hc->nscratch);
            goto fail;
        }
        uint64_t *arr = hc->scratch_arr.virt;
        for (int i = 0; i < hc->nscratch; i++) arr[i] = hc->scratch.phys + (uint64_t)i * PAGE_SIZE;
        ((uint64_t *)hc->dcbaa.virt)[0] = hc->scratch_arr.phys;
    }
    op_wr64(hc, OP_DCBAAP, hc->dcbaa.phys);

    /* Command ring (4.9.3). */
    if (xhci_ring_alloc(hc, &hc->cmd)) goto fail;
    op_wr64(hc, OP_CRCR, hc->cmd.mem.phys | CRCR_RCS);

    /* Event ring: one segment of 256 TRBs, the ERST with one entry (6.5). Write order:
     * ERSTSZ, ERDP, then ERSTBA (which makes the controller read the table, 4.9.4). */
    if (usb_dma_alloc(hc, &hc->evring, 1) || usb_dma_alloc(hc, &hc->erst, 1)) goto fail;
    hc->ev = hc->evring.virt;
    hc->ev_deq = 0;
    hc->ev_cycle = 1;
    uint32_t *erst = hc->erst.virt;
    erst[0] = (uint32_t)hc->evring.phys;
    erst[1] = (uint32_t)(hc->evring.phys >> 32);
    erst[2] = XHCI_RING_TRBS;
    ir_wr(hc, IR_ERSTSZ, 1);
    ir_wr64(hc, IR_ERDP, hc->evring.phys);
    ir_wr64(hc, IR_ERSTBA, hc->erst.phys);
    ir_wr(hc, IR_IMOD, 1000);                         /* at most one interrupt per 250 us */
    ir_wr(hc, IR_IMAN, IMAN_IE | IMAN_IP);
    op_wr(hc, OP_DNCTRL, 0x2);                        /* function wake notifications only */
    op_wr(hc, OP_USBSTS, STS_EINT | STS_PCD | STS_HSE);

    /* Run. */
    set_cmd_bits(hc, CMD_RS | CMD_INTE | CMD_HSEE, 0);
    if (wait_op(hc, OP_USBSTS, STS_HCH, 0, 100)) { kprintf("xhci: bus %d: controller does not run\n", bus); goto fail; }
    hc->running = 1;
    hc->next = usb_hcs;
    usb_hcs = hc;
    setup_interrupts(hc, pref, base, size);

    /* Port power (4.19.4): with Port Power Control the ports are off after a reset. */
    if (hc->hcc1 & (1u << 3)) {
        for (int p = 1; p <= hc->max_ports; p++) {
            uint32_t sc = xhci_portsc(hc, p);
            if (!(sc & PORT_PP)) portsc_wr(hc, p, (sc & PORT_PRESERVE) | PORT_PP);
        }
        timer_sleep_ms(20);
    }
    for (int p = 1; p <= hc->max_ports; p++) hc->ports[p - 1].changed = 1;   /* look at every port */
    kprintf("xhci: bus %d: running, interrupts: %s\n", bus, hc->irq_mode);
    return 0;
fail:
    /* Leave a half-initialised controller halted; its memory is not reused (it may still
     * hold pointers to it). */
    if (hc->op) set_cmd_bits(hc, 0, CMD_RS | CMD_INTE);
    kprintf("xhci: bus %d: controller not usable\n", bus);
    return -1;
}

int xhci_probe_all(int irq_pref) {
    int started = 0, bus = 1;
    const struct pci_device *pd;
    for (int i = 0; (pd = pci_find_class(0x0C, 0x03, 0x30, i)) != NULL; i++) {
        if (xhci_start(pd, bus, irq_pref) == 0) started++;
        bus++;
    }
    /* Older controllers: say so, once, rather than leaving the user wondering. */
    static const char *const names[] = { "UHCI", "OHCI", "EHCI" };
    static const uint8_t progif[] = { 0x00, 0x10, 0x20 };
    for (int k = 0; k < 3; k++)
        for (int i = 0; (pd = pci_find_class(0x0C, 0x03, progif[k], i)) != NULL; i++)
            kprintf("usb: %s controller %02x:%02x.%x is not supported (xHCI only)%s\n", names[k],
                    pd->bus, pd->dev, pd->func,
                    started ? "" : ": USB devices on it are not usable");
    return started;
}
