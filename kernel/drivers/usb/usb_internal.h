/* Internal interface of the USB stack (kernel/drivers/usb/). Owned by USB.
 *
 *   xhci.c  host controller: registers, rings, commands, events, transfers, root ports
 *   core.c  device model: enumeration, descriptors, standard requests, driver binding,
 *           the hotplug thread usbd, lsusb text, command line, DMA bookkeeping
 *   hub.c   hub class driver (external USB 2.0 and USB 3.x hubs)
 *   hid.c   HID keyboards (boot protocol, report-descriptor parsing), typematic, LEDs
 *   msc.c   mass storage: Bulk-Only Transport + SCSI, block devices "usbN"
 *
 * Concurrency (see the model in <kernel/proc.h>): one CPU, kernel code is not preempted.
 *  - Ring, slot table and transfer state are shared with interrupt context (the xHCI
 *    interrupt handler and the timer tick both run xhci_process_events), so they are only
 *    touched with interrupts disabled (irq_save). Completion callbacks (xfer->complete) run
 *    in that context: they must not sleep, log, allocate or issue commands.
 *  - Synchronous operations (commands, control/bulk transfers) SPIN until completion; they
 *    never sleep. Only enumeration delays (debounce, reset recovery) sleep, and only in
 *    usbd or at boot. So block I/O on a stick never sleeps (the VFS relies on that), and
 *    usbd cannot run while a process is in the middle of a USB transfer.
 *  - Enumeration, teardown and every class driver probe/disconnect run in usbd (or in
 *    usb_init at boot): one thread, so they are serialised. */
#ifndef USB_INTERNAL_H
#define USB_INTERNAL_H
#include <stddef.h>
#include <stdint.h>
#include <kernel/pci.h>

/* ---- errors (negative, Linux errno values) ---- */
#define USB_EIO        (-5)
#define USB_ENOMEM     (-12)
#define USB_EBUSY      (-16)
#define USB_ENODEV     (-19)    /* device unplugged */
#define USB_EINVAL     (-22)
#define USB_ESTALL     (-32)    /* EPIPE: the endpoint answered STALL */
#define USB_EPROTO     (-71)    /* transaction error (CRC, timeout on the wire, ...) */
#define USB_EOVERFLOW  (-75)    /* babble */
#define USB_ESHUTDOWN  (-108)   /* the host controller died */
#define USB_ETIMEDOUT  (-110)   /* no completion in time; the transfer was aborted */

/* ---- speeds: the xHCI default Protocol Speed IDs (xHCI 1.2, 7.2.2.1.1) ---- */
#define USB_SPEED_FULL   1
#define USB_SPEED_LOW    2
#define USB_SPEED_HIGH   3
#define USB_SPEED_SUPER  4
#define USB_SPEED_SUPERPLUS 5
const char *usb_speed_name(int speed);

/* ---- standard descriptors and requests (USB 2.0 chapter 9, USB 3.2 chapter 9) ---- */
#define USB_DT_DEVICE 1
#define USB_DT_CONFIG 2
#define USB_DT_STRING 3
#define USB_DT_INTERFACE 4
#define USB_DT_ENDPOINT 5
#define USB_DT_HID 0x21
#define USB_DT_REPORT 0x22
#define USB_DT_HUB 0x29
#define USB_DT_SS_HUB 0x2A
#define USB_DT_SS_EP_COMP 0x30

#define USB_REQ_GET_STATUS 0
#define USB_REQ_CLEAR_FEATURE 1
#define USB_REQ_SET_FEATURE 3
#define USB_REQ_SET_ADDRESS 5
#define USB_REQ_GET_DESCRIPTOR 6
#define USB_REQ_SET_CONFIGURATION 9
#define USB_REQ_SET_INTERFACE 11
#define USB_FEATURE_ENDPOINT_HALT 0

/* bmRequestType */
#define USB_RT_IN 0x80
#define USB_RT_STD 0x00
#define USB_RT_CLASS 0x20
#define USB_RT_DEV 0x00
#define USB_RT_INTF 0x01
#define USB_RT_EP 0x02
#define USB_RT_OTHER 0x03     /* hub ports */

/* Endpoint attributes */
#define USB_EP_CONTROL 0
#define USB_EP_ISOC 1
#define USB_EP_BULK 2
#define USB_EP_INTR 3

struct usb_setup {
    uint8_t bmRequestType, bRequest;
    uint16_t wValue, wIndex, wLength;
} __attribute__((packed));

/* ---- DMA memory: zeroed, physically contiguous pages, below 4 GiB unless the controller
 * has 64-bit addressing (AC64). Every page is counted (usb_dma_pages) so tests can check
 * that hotplug cycles return to the baseline. */
struct usb_dma {
    uint64_t phys;
    void *virt;
    uint32_t pages;
};
struct xhci;
int usb_dma_alloc(struct xhci *hc, struct usb_dma *d, uint32_t pages);
/* As usb_dma_alloc, aligned to `align_pages` pages (a power of two): used for buffers that
 * must not cross a 64 KiB boundary (one TRB may not, xHCI 1.2 6.4.1). */
int usb_dma_alloc_aligned(struct xhci *hc, struct usb_dma *d, uint32_t pages, uint32_t align_pages);
void usb_dma_free(struct usb_dma *d);
extern volatile long usb_dma_pages;

/* ---- rings ---- */
struct trb { uint32_t d[4]; };
#define XHCI_RING_TRBS 256           /* one page; the last TRB is the Link TRB */
struct xhci_ring {
    struct usb_dma mem;
    struct trb *trbs;
    uint32_t enq;                    /* next TRB we write */
    uint32_t cycle;                  /* producer cycle state */
};

/* ---- transfers ---- */
struct usb_device;
struct usb_ep;
struct usb_xfer;
typedef void (*usb_complete_t)(struct usb_xfer *x);

struct usb_xfer {
    struct usb_device *dev;
    uint8_t dci;                     /* xHCI Device Context Index: 1 = EP0, 2*n + in */
    uint8_t control, dir_in;
    struct usb_setup setup;          /* control transfers */
    void *buf;                       /* DMA buffer: virt and phys; must not cross 64 KiB */
    uint64_t buf_phys;
    uint32_t len;
    usb_complete_t complete;         /* called in interrupt context; NULL = synchronous */
    void *ctx;
    /* results (valid once done != 0) */
    volatile int done;
    int status;                      /* 0 or USB_E* */
    uint32_t actual;                 /* bytes transferred */
    uint32_t cc;                     /* raw xHCI completion code, for logs */
    /* private to xhci.c */
    uint64_t trb_first, trb_data, trb_last;
    uint8_t short_seen;
};

struct usb_ep {
    uint8_t dci, addr, attr;
    uint16_t maxp;                  /* wMaxPacketSize as in the descriptor (bits 12:11 too) */
    uint8_t interval;               /* bInterval as in the descriptor */
    uint8_t ss_burst;               /* SuperSpeed companion bMaxBurst */
    uint16_t ss_bpi;                /* SuperSpeed companion wBytesPerInterval */
    uint8_t enabled;
    struct xhci_ring ring;
    struct usb_xfer *cur;           /* the one outstanding transfer, or NULL */
};

/* ---- descriptors as parsed ---- */
#define USB_MAX_INTF 16
#define USB_MAX_EP_PER_INTF 8
struct usb_ep_info {
    uint8_t addr, attr, interval;
    uint16_t maxp;                   /* full wMaxPacketSize (bits 12:11 = HS extra transactions) */
    uint8_t ss_burst, ss_attr;       /* SuperSpeed companion */
    uint16_t ss_bpi;                 /* wBytesPerInterval */
};

struct usb_driver;
struct usb_interface {
    struct usb_device *dev;
    uint8_t num, cls, sub, proto, nep, nalt;
    struct usb_ep_info ep[USB_MAX_EP_PER_INTF];
    const uint8_t *extra;            /* class-specific descriptors after the interface one */
    uint16_t extra_len;
    const struct usb_driver *driver;
    void *drvdata;
    volatile uint8_t needs_recover;  /* set from interrupt context: usbd calls driver->recover */
};

struct usb_hub;
struct usb_device {
    struct xhci *hc;
    struct usb_device *parent;       /* hub, or NULL on a root port */
    struct usb_device *next;         /* hc->devices */
    uint32_t id;                     /* sequence number, for logs */
    int refs;
    volatile int gone;               /* unplugged (or controller dead): fail fast */
    int slot;
    uint8_t port;                    /* port on the parent hub, or the root port */
    uint8_t root_port;
    uint8_t speed;                   /* USB_SPEED_* */
    uint8_t psiv;                    /* Protocol Speed ID for the slot context */
    uint8_t hubs_above;              /* hubs between the root port and this device (0..5) */
    uint32_t route;                  /* xHCI route string (4 bits per hub tier) */
    uint8_t tt_slot, tt_port;        /* LS/FS behind a high-speed hub: its transaction translator */
    uint8_t tt_mtt;                  /* ... and that hub runs one TT per port (slot context MTT) */
    uint8_t mtt;                     /* this device is a high-speed hub in multi-TT mode */
    uint8_t address;                 /* assigned by the xHC (Address Device) */
    uint8_t configured;              /* SET_CONFIGURATION done; listed by lsusb */
    char path[24];                   /* "1-3.2": bus-rootport.hubport... */
    struct usb_dma ctx_out, ctx_in, ctrl_buf;
    struct usb_ep ep[32];            /* by DCI */
    uint8_t ddesc[18];
    uint8_t *cfg;                    /* kmalloc'd configuration descriptor (all of it) */
    uint16_t cfg_len;
    uint16_t langid;
    char manufacturer[48], product[48], serial[48];
    int nintf;
    struct usb_interface intf[USB_MAX_INTF];
    struct usb_hub *hub;             /* set by the hub driver */
};
static inline uint16_t usb_vid(const struct usb_device *d) { return (uint16_t)(d->ddesc[8] | d->ddesc[9] << 8); }
static inline uint16_t usb_pid(const struct usb_device *d) { return (uint16_t)(d->ddesc[10] | d->ddesc[11] << 8); }

/* ---- class drivers ---- */
struct usb_device_id {
    uint16_t vid, pid;               /* 0 = any */
    int16_t cls, sub, proto;         /* interface class triple, -1 = any */
};
#define USB_ID_END { 0, 0, -2, 0, 0 }
struct usb_driver {
    const char *name;
    const struct usb_device_id *ids;
    int (*probe)(struct usb_interface *intf);       /* usbd/boot context; 0 = bound */
    void (*disconnect)(struct usb_interface *intf); /* device gone or being removed */
    void (*recover)(struct usb_interface *intf);    /* usbd: after intf->needs_recover */
};
extern const struct usb_driver usb_hub_driver, usb_hid_driver, usb_msc_driver;

/* ---- host controller (xhci.c) ---- */
struct xhci_port {
    uint8_t major, minor;            /* protocol from the Supported Protocol capability */
    uint8_t psic;
    uint8_t pair;                    /* the port of the other protocol on the same connector (guess) */
    uint8_t resetting;               /* a reset is in progress: leave PRC/WRC to the resetter */
    volatile uint8_t changed;        /* usbd must look at this port */
    uint8_t enum_failed;             /* gave up on the device there until it is re-plugged */
    uint32_t psi[15];
    struct usb_device *dev;
};

struct xhci_cmd_wait { volatile int done; uint32_t cc, slot; };

struct xhci {
    int bus;                         /* 1-based bus number shown by lsusb */
    const struct pci_device *pci;
    uint8_t *mmio;                   /* BAR0 */
    uint8_t *op, *rt;
    uint32_t *db;
    uint16_t version;
    uint32_t hcs1, hcs2, hcs3, hcc1, hcc2;
    int max_slots, max_ports, csz, ac64, nscratch;
    struct usb_dma dcbaa, scratch_arr, scratch;
    struct xhci_ring cmd;
    struct xhci_cmd_wait cmds[XHCI_RING_TRBS];
    struct usb_dma erst, evring;
    struct trb *ev;
    uint32_t ev_deq, ev_cycle;
    struct xhci_port *ports;         /* [max_ports], index = port - 1 */
    struct usb_device *slots[256];
    struct usb_device *devices;      /* every device with a slot, newest first */
    const char *irq_mode;            /* "msi-x", "msi", "intx", "poll" */
    volatile uint64_t irqs, events;
    volatile int running, dead;
    volatile int hse;                /* host system error seen (logged by usbd) */
    struct xhci *next;
};
extern struct xhci *usb_hcs;          /* all controllers */

int xhci_probe_all(int irq_pref);    /* returns controllers started */
void xhci_process_events(struct xhci *hc);   /* interrupts disabled */
void xhci_tick(uint64_t tick);               /* timer tick: poll events, health check */
/* Root ports. */
uint32_t xhci_portsc(struct xhci *hc, int port);
void xhci_port_ack(struct xhci *hc, int port);  /* clear every change bit */
int xhci_port_reset(struct xhci *hc, int port, int *speed, int *psiv);
int xhci_port_connected(struct xhci *hc, int port);
/* Slots and contexts (sync commands, usbd/boot context). */
int xhci_enable_slot(struct xhci *hc);
int xhci_disable_slot(struct xhci *hc, int slot);
int xhci_address_device(struct usb_device *d);
int xhci_set_ep0_maxp(struct usb_device *d, uint16_t maxp);
int xhci_configure_eps(struct usb_device *d);        /* every ep[] with enabled set */
int xhci_update_hub(struct usb_device *d, int nports, int ttt, int mtt);
int xhci_ep_reinit(struct usb_device *d, int dci);  /* back to a clean state, data toggle 0 */
int xhci_ep_recover(struct usb_device *d, int dci); /* after an error: unhalt, skip the TD */
int xhci_ep_state(struct usb_device *d, int dci);
/* Transfers. */
int xhci_submit(struct usb_xfer *x);                 /* any context */
int xhci_wait(struct usb_xfer *x, uint64_t timeout_ms); /* spin; aborts on timeout */
void xhci_cancel(struct usb_xfer *x);                /* abort an async transfer (usbd) */
void xhci_fail_xfers(struct usb_device *d, int status);  /* interrupts disabled */
int xhci_ring_alloc(struct xhci *hc, struct xhci_ring *r);
void xhci_ring_free(struct xhci_ring *r);

/* ---- core (core.c) ---- */
extern int usb_debug;
extern int usb_kbd_force_report;
#define USB_DBG(...) do { if (usb_debug) kprintf(__VA_ARGS__); } while (0)
uint64_t usb_now_ms(void);
void usb_sleep_ms(uint64_t ms);       /* sleeps in usbd, waits at boot; never in an I/O path */
void usb_wake_usbd(void);             /* any context */
void usb_get(struct usb_device *d);
void usb_put(struct usb_device *d);
void usb_mark_gone(struct usb_device *d);  /* d and everything behind it; interrupts disabled */
/* Synchronous transfers (spin). Return bytes transferred (>= 0) or USB_E*. data may be any
 * kernel buffer (control: up to 4096 bytes, bounced through the device's control page). */
int usb_control(struct usb_device *d, uint8_t rt, uint8_t req, uint16_t value, uint16_t index,
                void *data, uint16_t len, uint64_t timeout_ms);
int usb_xfer_sync(struct usb_device *d, int dci, void *dma_virt, uint64_t dma_phys, uint32_t len,
                  uint64_t timeout_ms, uint32_t *actual);
int usb_clear_halt(struct usb_device *d, int dci);
int usb_get_descriptor(struct usb_device *d, uint8_t type, uint8_t index, uint16_t lang, void *buf, uint16_t len);
int usb_get_string(struct usb_device *d, uint8_t index, char *out, size_t cap);
/* Ports: enumerate whatever is on (parent, port) after the port has been reset. */
struct usb_device *usb_new_device(struct xhci *hc, struct usb_device *parent, int port, int speed, int psiv);
void usb_disconnect(struct usb_device *d);
int usb_presence_check(struct usb_device *d);  /* 0 = still there; may mark it gone */
static inline int usb_ep_dci(uint8_t ep_addr) { return (ep_addr & 0x0F) * 2 + ((ep_addr & 0x80) ? 1 : 0); }
const char *usb_class_name(int cls);
const char *usb_err_name(int status);

/* ---- hub.c ---- */
int hub_port_changed_pending(struct usb_device *hub, int port);   /* status-change bit set */
int hub_port_still_connected(struct usb_device *hub, int port);   /* GET_STATUS: 1 yes, 0 no, <0 error */
void hub_remove_children(struct usb_device *hub);
/* Set hub's child pointer for port; with child NULL only if it still is `expect`. */
void hub_set_child(struct usb_device *hub, int port, struct usb_device *child, struct usb_device *expect);
void hub_work(struct usb_device *hub);   /* usbd: process the ports the hub reported changed */
int hub_has_work(struct usb_device *hub);

/* ---- hid.c ---- */
void hid_tick(uint64_t now_ms);          /* interrupts disabled: typematic, LED updates */
#endif
