/* Intel 8254x / 82574 gigabit Ethernet: 82540EM (PCI 8086:100e, QEMU "e1000", UTM's
 * default card), 82545EM (8086:100f, QEMU "e1000-82545em") and 82574L (8086:10d3, QEMU
 * "e1000e"). One driver: the two families share the register layout we use (legacy
 * descriptors, RAL/RAH, MTA, RCTL/TCTL); they differ in the EEPROM read register and in the
 * interrupt options (the 82574L has MSI and MSI-X, the 82540EM only INTx).
 *
 * References: Intel "PCI/PCI-X Family of Gigabit Ethernet Controllers Software Developer's
 * Manual" (8254x SDM, rev 4.0): section 13 registers, 14 initialisation, 3.2/3.3 descriptors.
 * Intel 82574 GbE Controller Datasheet (rev 3.4): 10.2 registers, 4.6 initialisation, 7.3
 * interrupts.
 *
 * Interrupts, best first (always logged; "net=poll|intx|msi" on the command line forces one):
 *   MSI   - 82574L only: a vector from irq_alloc_vector, the MSI capability pointed at the
 *           boot CPU's local APIC. Verified at start-up by raising an interrupt through ICS.
 *   INTx  - the PCI interrupt pin, routed by the chipset. With ACPI (milestone 5, the
 *           default) the route comes from the firmware's _PRT: irq_register_pci() in
 *           kernel/acpi/pci_irq.c (docs/acpi.md) programs the IOAPIC line and shares it with
 *           other devices. When ACPI cannot route (acpi=off, acpi=noaml, no _PRT entry) the
 *           old fallback is used: the fixed routing of the Intel ICH9 (the chipset QEMU's and
 *           UTM's "q35" machine emulates) ONLY if the LPC bridge at 00:1f.0 is an ICH9
 *           (8086:2918) whose PIRQ routing registers (LPC config 0x60-0x63, 0x68-0x6b, ICH9
 *           datasheet 13.1.13/13.1.18) route some PIRQ to the IRQ the firmware wrote into the
 *           device's Interrupt Line register. That IRQ is then an ISA IRQ (10 or 11 with
 *           OVMF) whose MADT override makes it level-triggered. Either way verified with a
 *           self-raised interrupt.
 *   poll  - no interrupt at all: the 1 kHz tick looks at the next receive descriptor and wakes
 *           netd when a frame is there.
 * In every mode the interrupt handler only acknowledges (reading ICR clears it), masks the
 * card (IMC) and wakes netd; netd drains the rings and unmasks (IMS) - Linux's NAPI scheme,
 * which also coalesces interrupts under load. */
#include <kernel/acpi_irq.h>
#include <kernel/core.h>
#include <kernel/io.h>
#include <kernel/irq.h>
#include <kernel/mm.h>
#include <kernel/net.h>
#include <kernel/pci.h>
#include <kernel/printk.h>
#include <kernel/storage.h>
#include <kernel/string.h>
#include <kernel/timer.h>

/* registers (8254x SDM table 13-2; same offsets on the 82574) */
#define REG_CTRL 0x0000
#define REG_STATUS 0x0008
#define REG_EECD 0x0010
#define REG_EERD 0x0014
#define REG_CTRL_EXT 0x0018
#define REG_ICR 0x00c0
#define REG_ITR 0x00c4
#define REG_ICS 0x00c8
#define REG_IMS 0x00d0
#define REG_IMC 0x00d8
#define REG_RCTL 0x0100
#define REG_TCTL 0x0400
#define REG_TIPG 0x0410
#define REG_RDBAL 0x2800
#define REG_RDBAH 0x2804
#define REG_RDLEN 0x2808
#define REG_RDH 0x2810
#define REG_RDT 0x2818
#define REG_RDTR 0x2820
#define REG_RADV 0x282c
#define REG_TDBAL 0x3800
#define REG_TDBAH 0x3804
#define REG_TDLEN 0x3808
#define REG_TDH 0x3810
#define REG_TDT 0x3818
#define REG_TIDV 0x3820
#define REG_CRCERRS 0x4000
#define REG_MPC 0x4010
#define REG_RNBC 0x40a0
#define REG_MTA 0x5200
#define REG_RAL0 0x5400
#define REG_RAH0 0x5404

#define CTRL_FD (1u << 0)
#define CTRL_LRST (1u << 3)
#define CTRL_ASDE (1u << 5)
#define CTRL_SLU (1u << 6)
#define CTRL_ILOS (1u << 7)
#define CTRL_RST (1u << 26)
#define CTRL_VME (1u << 30)
#define CTRL_PHY_RST (1u << 31)
#define STATUS_LU (1u << 1)

#define RCTL_EN (1u << 1)
#define RCTL_SBP (1u << 2)
#define RCTL_UPE (1u << 3)
#define RCTL_MPE (1u << 4)
#define RCTL_LPE (1u << 5)
#define RCTL_BAM (1u << 15)
#define RCTL_SECRC (1u << 26)       /* strip the Ethernet CRC */

#define TCTL_EN (1u << 1)
#define TCTL_PSP (1u << 3)          /* pad short packets to 64 bytes */
#define TCTL_CT(x) ((uint32_t)(x) << 4)
#define TCTL_COLD(x) ((uint32_t)(x) << 12)
#define TCTL_RTLC (1u << 24)

#define ICR_TXDW (1u << 0)
#define ICR_LSC (1u << 2)
#define ICR_RXSEQ (1u << 3)
#define ICR_RXDMT0 (1u << 4)
#define ICR_RXO (1u << 6)
#define ICR_RXT0 (1u << 7)
#define IMS_WANTED (ICR_LSC | ICR_RXSEQ | ICR_RXDMT0 | ICR_RXO | ICR_RXT0)

#define RXD_DD 0x01
#define RXD_EOP 0x02
#define RXE_MASK 0xef               /* CE, SE, SEQ, CXE, RXE (not IPE/TCPE) */
#define TXD_EOP 0x01
#define TXD_IFCS 0x02
#define TXD_RS 0x08
#define TXD_DD 0x01

#define NRX 1024                    /* 2 MiB of receive buffers: bursts while netd waits for the CPU */
#define NTX 512
#define BUFSZ 2048
#define ETH_FRAME_MAX 1514          /* without FCS; MTU 1500 */

struct rx_desc { uint64_t addr; uint16_t length, csum; uint8_t status, errors; uint16_t special; };
struct tx_desc { uint64_t addr; uint16_t length; uint8_t cso, cmd, status, css; uint16_t special; };
_Static_assert(sizeof(struct rx_desc) == 16, "rx descriptor");
_Static_assert(sizeof(struct tx_desc) == 16, "tx descriptor");

struct e1000 {
    struct netif nif;
    const struct pci_device *pci;
    uint8_t *mmio;
    const char *model;
    int is_82574;
    struct dma_buf rxr, txr, rxb, txb;
    volatile struct rx_desc *rx;
    volatile struct tx_desc *tx;
    uint32_t rx_next;               /* next descriptor the card will fill */
    uint32_t tx_tail, tx_clean;     /* next free / oldest in flight */
    int discarding;                 /* inside a frame that spans descriptors: drop to EOP */
    int mpc_plain;                  /* MPC does not clear on read (QEMU) */
    uint32_t mpc_last;
    volatile uint32_t irqs;
    int isa_irq;
    struct e1000 *isa_next;         /* other cards on the same INTx line */
};

#define MAX_CARDS 4
static struct e1000 *cards[MAX_CARDS];
static int ncards;
static struct e1000 *isa_users[16];

static inline uint32_t rd(struct e1000 *e, uint32_t r) { return mmio_read32(e->mmio + r); }
static inline void wr(struct e1000 *e, uint32_t r, uint32_t v) { mmio_write32(e->mmio + r, v); }
#define barrier() __asm__ volatile("" ::: "memory")

/* ---- interrupts ----------------------------------------------------------------------- */

/* Common part: acknowledge, mask until netd has polled, wake netd. Returns 1 if it was us. */
static int e1000_ack(struct e1000 *e) {
    uint32_t icr = rd(e, REG_ICR);              /* read-to-clear (8254x SDM 13.4.17) */
    if (!icr) return 0;                         /* shared INTx line: another device */
    e->irqs++;
    wr(e, REG_IMC, 0xffffffff);
    net_kick();
    return 1;
}

static void e1000_msi_handler(struct interrupt_frame *f, void *ctx) {
    (void)f;
    e1000_ack(ctx);
}

/* ctx = the IRQ number: every card on the line is asked (level-triggered sharing). */
static void e1000_isa_handler(struct interrupt_frame *f, void *ctx) {
    (void)f;
    for (struct e1000 *e = isa_users[(uintptr_t)ctx]; e; e = e->isa_next) e1000_ack(e);
}

static void e1000_irq_enable(struct netif *nif) {
    struct e1000 *e = nif->priv;
    wr(e, REG_IMS, IMS_WANTED);
}

/* Raise LSC through ICS and wait for the handler to see it (interrupts are on). */
static int irq_selftest(struct e1000 *e) {
    uint32_t before = e->irqs;
    wr(e, REG_IMS, ICR_LSC);
    wr(e, REG_ICS, ICR_LSC);
    for (int i = 0; i < 100 && e->irqs == before; i++) timer_sleep_ms(1);
    wr(e, REG_IMC, 0xffffffff);
    rd(e, REG_ICR);
    return e->irqs != before;
}

static uint8_t find_cap(const struct pci_device *d, uint8_t id) {
    if (!(pci_read16(d, 0x06) & (1u << 4))) return 0;     /* no capability list */
    uint8_t p = pci_read8(d, 0x34) & 0xfc;
    for (int guard = 0; p && guard < 48; guard++) {
        if (pci_read8(d, p) == id) return p;
        p = pci_read8(d, (uint16_t)(p + 1)) & 0xfc;
    }
    return 0;
}

/* MSI (PCI Local Bus 3.0, 6.8.1): address 0xFEE0_0000 | dest APIC ID << 12 (fixed delivery,
 * physical mode), data = vector (edge). */
static int setup_msi(struct e1000 *e) {
    uint8_t cap = find_cap(e->pci, 0x05);
    if (!cap) return -1;
    uint32_t apic = lapic_id();
    if (apic > 255) return -1;                  /* would need interrupt remapping */
    int vec = irq_alloc_vector(e1000_msi_handler, e);
    if (vec < 0) return -1;
    uint16_t ctl = pci_read16(e->pci, (uint16_t)(cap + 2));
    int is64 = (ctl & (1u << 7)) != 0;
    pci_write32(e->pci, (uint16_t)(cap + 4), 0xfee00000u | (apic << 12));
    if (is64) {
        pci_write32(e->pci, (uint16_t)(cap + 8), 0);
        pci_write16(e->pci, (uint16_t)(cap + 12), (uint16_t)vec);
    } else {
        pci_write16(e->pci, (uint16_t)(cap + 8), (uint16_t)vec);
    }
    ctl &= (uint16_t)~(7u << 4);                /* one message */
    pci_write16(e->pci, (uint16_t)(cap + 2), (uint16_t)(ctl | 1));
    pci_write16(e->pci, 0x04, (uint16_t)(pci_read16(e->pci, 0x04) | (1u << 10)));  /* INTx off */
    if (!irq_selftest(e)) {
        pci_write16(e->pci, (uint16_t)(cap + 2), ctl);   /* MSI off again */
        pci_write16(e->pci, 0x04, (uint16_t)(pci_read16(e->pci, 0x04) & ~(1u << 10)));
        kprintf("e1000: %s: MSI vector 0x%x did not fire; falling back\n", e->nif.name, vec);
        return -1;
    }
    kprintf("e1000: %s: MSI vector 0x%x -> APIC %u\n", e->nif.name, vec, apic);
    return 0;
}

/* INTx through the ACPI _PRT (kernel/acpi/pci_irq.c). The line may be shared with other
 * devices: the ACPI layer calls every handler on it, e1000_ack() tells ours apart (ICR).
 * Returns 0 (working) or 1 (ACPI cannot route, or no interrupt arrived: use the ICH9
 * fallback below, which has its own checks). */
static void e1000_pci_handler(struct interrupt_frame *f, void *ctx) {
    (void)f;
    e1000_ack(ctx);
}

static int setup_intx_acpi(struct e1000 *e) {
    int vec = irq_register_pci(e->pci, e1000_pci_handler, e);
    if (vec < 0) return 1;                      /* logged by the ACPI code when it matters */
    pci_write16(e->pci, 0x04, (uint16_t)(pci_read16(e->pci, 0x04) & ~(1u << 10)));   /* INTx on */
    if (!irq_selftest(e)) {
        kprintf("e1000: %s: INTx via ACPI (vector 0x%x) did not fire; falling back\n", e->nif.name, vec);
        irq_unregister_pci(e->pci, e1000_pci_handler, e);
        return 1;
    }
    kprintf("e1000: %s: INTx pin %c, ACPI _PRT routing -> vector 0x%x (level, shared)\n", e->nif.name,
            'A' + pci_read8(e->pci, 0x3d) - 1, vec);
    return 0;
}

/* The chipset check that makes the INTx routing trustworthy (see the top of the file). */
static int ich9_routes_irq(uint8_t irq) {
    const struct pci_device *lpc = NULL;
    for (int i = 0; i < pci_device_count(); i++) {
        const struct pci_device *d = pci_get_device(i);
        if (d->bus == 0 && d->dev == 0x1f && d->func == 0) { lpc = d; break; }
    }
    if (!lpc || lpc->vendor_id != 0x8086 || lpc->device_id != 0x2918) return 0;
    static const uint16_t regs[8] = { 0x60, 0x61, 0x62, 0x63, 0x68, 0x69, 0x6a, 0x6b };
    for (int i = 0; i < 8; i++) {
        uint8_t v = pci_read8(lpc, regs[i]);
        if (!(v & 0x80) && (v & 0x0f) == irq) return 1;     /* bit 7 = routing disabled */
    }
    return 0;
}

static int setup_intx(struct e1000 *e) {
    int r = setup_intx_acpi(e);
    if (r <= 0) return r;
    uint8_t pin = pci_read8(e->pci, 0x3d), line = pci_read8(e->pci, 0x3c);
    if (pin == 0 || pin > 4 || line == 0 || line >= 16) {
        kprintf("e1000: %s: no usable INTx (pin %u, line %u)\n", e->nif.name, pin, line);
        return -1;
    }
    if (!ich9_routes_irq(line)) {
        kprintf("e1000: %s: chipset is not an ICH9 routing IRQ %u (no ACPI _PRT support): no INTx\n",
                e->nif.name, line);
        return -1;
    }
    pci_write16(e->pci, 0x04, (uint16_t)(pci_read16(e->pci, 0x04) & ~(1u << 10)));   /* INTx on */
    if (isa_users[line]) {                      /* second card on the same line: share */
        e->isa_next = isa_users[line];
        isa_users[line] = e;
    } else {
        isa_users[line] = e;
        if (irq_register_isa(line, e1000_isa_handler, (void *)(uintptr_t)line) < 0) {
            isa_users[line] = NULL;
            kprintf("e1000: %s: cannot register ISA IRQ %u\n", e->nif.name, line);
            return -1;
        }
    }
    e->isa_irq = line;
    if (!irq_selftest(e)) {
        kprintf("e1000: %s: INTx (IRQ %u) did not fire; falling back\n", e->nif.name, line);
        if (isa_users[line] == e) {
            isa_users[line] = e->isa_next;
            if (!e->isa_next) irq_mask_isa(line);
        }
        e->isa_irq = 0;
        return -1;
    }
    kprintf("e1000: %s: INTx pin %c, ICH9 PIRQ routing -> IRQ %u (level)\n", e->nif.name,
            'A' + pin - 1, line);
    return 0;
}

/* ---- data path -------------------------------------------------------------------------- */

static void tx_reclaim(struct e1000 *e) {
    while (e->tx_clean != e->tx_tail && (e->tx[e->tx_clean].status & TXD_DD)) {
        e->tx[e->tx_clean].status = 0;
        e->tx_clean = (e->tx_clean + 1) % NTX;
    }
}

static int e1000_xmit(struct netif *nif, struct pkt *p) {
    struct e1000 *e = nif->priv;
    tx_reclaim(e);
    uint32_t next = (e->tx_tail + 1) % NTX;
    if (p->len > ETH_FRAME_MAX || p->len < ETH_HLEN || next == e->tx_clean) {
        nif->st.tx_dropped++;
        pkt_free(p);
        return -105;                            /* ENOBUFS: ring full (or bad length) */
    }
    uint32_t i = e->tx_tail;
    memcpy((uint8_t *)e->txb.virt + (size_t)i * BUFSZ, p->data, p->len);
    e->tx[i].addr = e->txb.phys + (uint64_t)i * BUFSZ;
    e->tx[i].length = (uint16_t)p->len;
    e->tx[i].cso = 0;
    e->tx[i].css = 0;
    e->tx[i].special = 0;
    e->tx[i].status = 0;
    e->tx[i].cmd = TXD_EOP | TXD_IFCS | TXD_RS;
    nif->st.tx_packets++;
    nif->st.tx_bytes += p->len;
    pkt_free(p);
    e->tx_tail = next;
    barrier();                                  /* descriptor before the doorbell */
    wr(e, REG_TDT, next);
    return 0;
}

static int e1000_rx_pending(struct netif *nif) {
    struct e1000 *e = nif->priv;
    return (e->rx[e->rx_next].status & RXD_DD) != 0;
}

static int e1000_poll(struct netif *nif, int budget) {
    struct e1000 *e = nif->priv;
    tx_reclaim(e);
    int n = 0;
    uint32_t last = NRX;
    while (n < budget) {
        volatile struct rx_desc *d = &e->rx[e->rx_next];
        uint8_t st = d->status;
        if (!(st & RXD_DD)) break;
        barrier();                              /* read the rest after seeing DD */
        uint16_t len = d->length;
        uint8_t err = d->errors;
        if (e->discarding || !(st & RXD_EOP) || (err & RXE_MASK) || len < ETH_HLEN || len > BUFSZ) {
            nif->st.rx_errors++;
            e->discarding = !(st & RXD_EOP);    /* jumbo frame: skip its other pieces */
        } else {
            struct pkt *p = pkt_alloc(len);
            if (!p) {
                nif->st.rx_dropped++;
            } else {
                memcpy(pkt_put(p, len), (uint8_t *)e->rxb.virt + (size_t)e->rx_next * BUFSZ, len);
                netif_rx(nif, p);
            }
        }
        d->status = 0;
        last = e->rx_next;
        e->rx_next = (e->rx_next + 1) % NRX;
        n++;
    }
    if (last != NRX) {
        barrier();
        wr(e, REG_RDT, last);                   /* hand the buffers back to the card */
    }
    /* Missed packets (receive ring full). The 8254x SDM says the statistics registers clear
     * on read; QEMU's MPC does not (a plain counter). Tell them apart by reading twice. */
    uint32_t missed = rd(e, REG_MPC);
    if (e->mpc_plain) {
        nif->st.rx_dropped += missed - e->mpc_last;
        e->mpc_last = missed;
    } else if (missed) {
        uint32_t again = rd(e, REG_MPC);
        if (again == missed) {
            e->mpc_plain = 1;
            nif->st.rx_dropped += missed;
            e->mpc_last = missed;
        } else {
            nif->st.rx_dropped += missed + again;
        }
    }
    return n;
}

static void e1000_set_rx_mode(struct netif *nif) {
    struct e1000 *e = nif->priv;
    uint32_t r = rd(e, REG_RCTL) & ~(RCTL_UPE | RCTL_MPE);
    if (nif->flags & IFF_PROMISC) r |= RCTL_UPE | RCTL_MPE;
    else if (nif->flags & IFF_ALLMULTI) r |= RCTL_MPE;
    wr(e, REG_RCTL, r);
}

static int e1000_link_up(struct netif *nif) {
    struct e1000 *e = nif->priv;
    return (rd(e, REG_STATUS) & STATUS_LU) != 0;
}

static const struct netif_ops e1000_ops = {
    .xmit = e1000_xmit, .poll = e1000_poll, .rx_pending = e1000_rx_pending,
    .irq_enable = e1000_irq_enable, .set_rx_mode = e1000_set_rx_mode, .link_up = e1000_link_up,
};

/* ---- initialisation --------------------------------------------------------------------------- */

/* EEPROM word through EERD (8254x SDM 13.4.4; 82574 datasheet 10.2.2.4: different field
 * positions). */
static int eeprom_read(struct e1000 *e, uint8_t addr, uint16_t *out) {
    uint32_t start, done_bit;
    if (e->is_82574) { start = ((uint32_t)addr << 2) | 1; done_bit = 1u << 1; }
    else { start = ((uint32_t)addr << 8) | 1; done_bit = 1u << 4; }
    wr(e, REG_EERD, start);
    for (int i = 0; i < 10000; i++) {
        uint32_t v = rd(e, REG_EERD);
        if (v & done_bit) { *out = (uint16_t)(v >> 16); return 0; }
        timer_udelay(1);
    }
    return -1;
}

static int mac_ok(const uint8_t m[6]) {
    static const uint8_t zero[6], ones[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
    return memcmp(m, zero, 6) && memcmp(m, ones, 6) && !(m[0] & 1);
}

static void read_mac(struct e1000 *e, uint8_t mac[6]) {
    uint16_t w[3];
    if (!eeprom_read(e, 0, &w[0]) && !eeprom_read(e, 1, &w[1]) && !eeprom_read(e, 2, &w[2])) {
        for (int i = 0; i < 3; i++) { mac[2 * i] = (uint8_t)w[i]; mac[2 * i + 1] = (uint8_t)(w[i] >> 8); }
        if (mac_ok(mac)) return;
    }
    /* Fallback: the receive address the firmware/hardware loaded (RAH.AV set). */
    uint32_t lo = rd(e, REG_RAL0), hi = rd(e, REG_RAH0);
    for (int i = 0; i < 4; i++) mac[i] = (uint8_t)(lo >> (8 * i));
    mac[4] = (uint8_t)hi;
    mac[5] = (uint8_t)(hi >> 8);
    if ((hi & (1u << 31)) && mac_ok(mac)) return;
    /* Last resort: a random locally administered address. */
    uint64_t r = net_random();
    for (int i = 0; i < 6; i++) mac[i] = (uint8_t)(r >> (8 * i));
    mac[0] = (uint8_t)((mac[0] & 0xfe) | 0x02);
    kprintf("e1000: no valid MAC in EEPROM or RAL/RAH; using a random one\n");
}

static int e1000_reset(struct e1000 *e) {
    wr(e, REG_IMC, 0xffffffff);
    wr(e, REG_RCTL, 0);
    wr(e, REG_TCTL, TCTL_PSP);
    rd(e, REG_STATUS);
    timer_sleep_ms(10);                          /* let pending DMA finish (SDM 14.5) */
    wr(e, REG_CTRL, rd(e, REG_CTRL) | CTRL_RST);
    timer_sleep_ms(1);
    for (int i = 0; i < 100 && (rd(e, REG_CTRL) & CTRL_RST); i++) timer_sleep_ms(1);
    if (rd(e, REG_CTRL) & CTRL_RST) return -1;
    wr(e, REG_IMC, 0xffffffff);
    rd(e, REG_ICR);
    return 0;
}

static int e1000_probe(const struct pci_device *d, const char *model, int is_82574) {
    if (ncards >= MAX_CARDS) return -1;
    uint64_t size;
    int is_mmio;
    uint64_t base = pci_bar(d, 0, &size, &is_mmio);
    if (!base || !is_mmio) {
        kprintf("e1000: %02x:%02x.%x: BAR0 is not a memory BAR\n", d->bus, d->dev, d->func);
        return -1;
    }
    struct e1000 *e = kzalloc(sizeof *e);
    if (!e) return -1;
    e->pci = d;
    e->model = model;
    e->is_82574 = is_82574;
    /* memory space + bus master (the card DMAs descriptors and frames) */
    pci_write16(d, 0x04, (uint16_t)(pci_read16(d, 0x04) | 0x0006));
    e->mmio = vmm_map_mmio(base, size < 0x20000 ? 0x20000 : (size_t)size);
    if (!e->mmio || e1000_reset(e) < 0) {
        kprintf("e1000: %02x:%02x.%x: reset failed\n", d->bus, d->dev, d->func);
        kfree(e);
        return -1;
    }
    if (dma_alloc(&e->rxr, NRX * sizeof(struct rx_desc) / 4096, 0) ||
        dma_alloc(&e->txr, NTX * sizeof(struct tx_desc) / 4096, 0) ||
        dma_alloc(&e->rxb, NRX * BUFSZ / 4096, 0) || dma_alloc(&e->txb, NTX * BUFSZ / 4096, 0)) {
        kprintf("e1000: out of DMA memory\n");
        return -1;                               /* (the pages are not given back: rare) */
    }
    e->rx = e->rxr.virt;
    e->tx = e->txr.virt;
    read_mac(e, e->nif.mac);

    /* Receive address 0 = our MAC (8254x SDM 13.5.2), multicast table cleared. */
    const uint8_t *m = e->nif.mac;
    wr(e, REG_RAL0, (uint32_t)m[0] | (uint32_t)m[1] << 8 | (uint32_t)m[2] << 16 | (uint32_t)m[3] << 24);
    wr(e, REG_RAH0, (uint32_t)m[4] | (uint32_t)m[5] << 8 | (1u << 31));
    for (int i = 0; i < 128; i++) wr(e, REG_MTA + 4 * (uint32_t)i, 0);

    /* Link: set link up, auto speed detection (SDM 14.3; QEMU brings the link up at once,
     * real hardware negotiates in the PHY within a few seconds). */
    uint32_t ctrl = rd(e, REG_CTRL);
    ctrl |= CTRL_SLU | CTRL_ASDE;
    ctrl &= ~(CTRL_LRST | CTRL_PHY_RST | CTRL_ILOS | CTRL_VME);
    wr(e, REG_CTRL, ctrl);

    /* Receive ring (SDM 14.4): all buffers but one owned by the card. */
    for (uint32_t i = 0; i < NRX; i++) {
        e->rx[i].addr = e->rxb.phys + (uint64_t)i * BUFSZ;
        e->rx[i].status = 0;
    }
    wr(e, REG_RDBAL, (uint32_t)e->rxr.phys);
    wr(e, REG_RDBAH, (uint32_t)(e->rxr.phys >> 32));
    wr(e, REG_RDLEN, NRX * sizeof(struct rx_desc));
    wr(e, REG_RDH, 0);
    wr(e, REG_RDT, NRX - 1);
    wr(e, REG_RDTR, 0);
    wr(e, REG_RADV, 0);
    e->rx_next = 0;
    wr(e, REG_RCTL, RCTL_EN | RCTL_BAM | RCTL_SECRC);   /* 2048-byte buffers (BSIZE 00) */

    /* Transmit ring (SDM 14.5). */
    wr(e, REG_TDBAL, (uint32_t)e->txr.phys);
    wr(e, REG_TDBAH, (uint32_t)(e->txr.phys >> 32));
    wr(e, REG_TDLEN, NTX * sizeof(struct tx_desc));
    wr(e, REG_TDH, 0);
    wr(e, REG_TDT, 0);
    wr(e, REG_TIDV, 0);
    e->tx_tail = e->tx_clean = 0;
    wr(e, REG_TIPG, 10 | (8u << 10) | (6u << 20));      /* IEEE 802.3 IPG, copper */
    wr(e, REG_TCTL, TCTL_EN | TCTL_PSP | TCTL_CT(0x0f) | TCTL_COLD(0x40) | TCTL_RTLC);
    /* Interrupt throttling: at most ~20000 interrupts/s (ITR in 256 ns units). */
    wr(e, REG_ITR, 200);

    e->nif.mtu = 1500;
    e->nif.flags = IFF_UP | IFF_BROADCAST | IFF_MULTICAST;
    e->nif.ops = &e1000_ops;
    e->nif.priv = e;
    e->nif.driver = model;
    netif_register(&e->nif, "eth");

    int pref = net_irq_pref();
    int ok = -1;
    if (pref == NET_IRQ_POLL) {
        kprintf("e1000: %s: polling requested (net=poll)\n", e->nif.name);
    } else {
        if (pref != NET_IRQ_INTX && is_82574) {
            ok = setup_msi(e);
            if (ok == 0) e->nif.irq_mode = "msi";
        } else if (pref == NET_IRQ_MSI) {
            kprintf("e1000: %s: %s has no MSI\n", e->nif.name, model);
        }
        if (ok < 0 && pref != NET_IRQ_MSI) {
            ok = setup_intx(e);
            if (ok == 0) e->nif.irq_mode = "intx";
        }
    }
    if (ok < 0) {
        net_use_polling(&e->nif);
        kprintf("e1000: %s: no interrupts; polling from the timer tick\n", e->nif.name);
    } else {
        e1000_irq_enable(&e->nif);
    }
    cards[ncards++] = e;
    return 0;
}

int e1000_probe_all(void) {
    static const struct { uint16_t id; const char *model; int is_82574; } ids[] = {
        { 0x100e, "e1000 (Intel 82540EM)", 0 },
        { 0x100f, "e1000 (Intel 82545EM)", 0 },
        { 0x10d3, "e1000e (Intel 82574L)", 1 },
    };
    int n = 0;
    for (unsigned k = 0; k < sizeof ids / sizeof ids[0]; k++) {
        const struct pci_device *d;
        for (int i = 0; (d = pci_find_id(0x8086, ids[k].id, i)) != NULL; i++)
            if (e1000_probe(d, ids[k].model, ids[k].is_82574) == 0) n++;
    }
    return n;
}

/* Is d driven by this file? (for the "no driver" report) */
int e1000_drives(const struct pci_device *d) {
    for (int i = 0; i < ncards; i++) if (cards[i]->pci == d) return 1;
    return 0;
}
