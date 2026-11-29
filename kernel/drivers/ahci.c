/* AHCI (Serial ATA AHCI 1.3.1) driver: polled, one command slot per port, synchronous.
 *
 * Per controller (PCI class 01.06.01): memory + bus-master enable, ABAR (BAR5) mapping,
 * BIOS/OS handoff (§10.6), AHCI enable, HBA reset with CAP/PI preserved (§10.4.3), then for
 * every implemented port: idle the port (§10.1.2), program the command list / FIS area,
 * spin-up + link detection with COMRESET fallback (§10.4.2), signature check (ATA only),
 * start, IDENTIFY DEVICE, register "ahciN" and scan its partition table.
 *
 * I/O: READ/WRITE DMA EXT (LBA28 READ/WRITE DMA fallback). The PRDT is built from the physical
 * pages behind the caller's buffer (heap/stack buffers are not physically contiguous), merging
 * contiguous pages; odd-aligned buffers or pages above 4 GiB on a 32-bit HBA go through a
 * per-port bounce buffer. Every wait is bounded; a failed command (TFES, fatal error bits or
 * a timeout) is logged with PxTFD/PxSERR/PxIS, the port is recovered (§6.2.2.1) and the
 * request fails with BLK_EIO / BLK_ETIMEDOUT. No interrupts: PxIE = 0, GHC.IE = 0. */
#include <kernel/block.h>
#include <kernel/io.h>
#include <kernel/mm.h>
#include <kernel/pci.h>
#include <kernel/printk.h>
#include <kernel/storage.h>
#include <kernel/string.h>
#include <kernel/timer.h>

/* ---- HBA (generic host control) registers, AHCI §3.1 */
#define HBA_CAP   0x00
#define HBA_GHC   0x04
#define HBA_IS    0x08
#define HBA_PI    0x0C
#define HBA_VS    0x10
#define HBA_CAP2  0x24
#define HBA_BOHC  0x28

#define CAP_S64A  (1u << 31)
#define CAP_SSS   (1u << 27)
#define CAP_SCLO  (1u << 24)
#define CAP_SAM   (1u << 18)
#define CAP2_BOH  (1u << 0)
#define GHC_HR    (1u << 0)
#define GHC_IE    (1u << 1)
#define GHC_AE    (1u << 31)
#define BOHC_BOS  (1u << 0)
#define BOHC_OOS  (1u << 1)
#define BOHC_BB   (1u << 4)

/* ---- Port registers, AHCI §3.3 (port n at 0x100 + n * 0x80) */
#define PX_CLB   0x00
#define PX_CLBU  0x04
#define PX_FB    0x08
#define PX_FBU   0x0C
#define PX_IS    0x10
#define PX_IE    0x14
#define PX_CMD   0x18
#define PX_TFD   0x20
#define PX_SIG   0x24
#define PX_SSTS  0x28
#define PX_SCTL  0x2C
#define PX_SERR  0x30
#define PX_SACT  0x34
#define PX_CI    0x38

#define CMD_ST   (1u << 0)
#define CMD_SUD  (1u << 1)
#define CMD_POD  (1u << 2)
#define CMD_CLO  (1u << 3)
#define CMD_FRE  (1u << 4)
#define CMD_FR   (1u << 14)
#define CMD_CR   (1u << 15)
#define CMD_CPD  (1u << 20)
#define CMD_ICC_MASK   (0xFu << 28)
#define CMD_ICC_ACTIVE (1u << 28)

#define TFD_ERR  0x01
#define TFD_DRQ  0x08
#define TFD_BSY  0x80

#define IS_TFES  (1u << 30)
#define IS_HBFS  (1u << 29)
#define IS_HBDS  (1u << 28)
#define IS_IFS   (1u << 27)
#define IS_FATAL (IS_TFES | IS_HBFS | IS_HBDS | IS_IFS)

#define SIG_ATA   0x00000101u
#define SIG_ATAPI 0xEB140101u
#define SIG_SEMB  0xC33C0101u
#define SIG_PM    0x96690101u

/* ATA commands (ACS-3) */
#define ATA_READ_DMA       0xC8
#define ATA_READ_DMA_EXT   0x25
#define ATA_WRITE_DMA      0xCA
#define ATA_WRITE_DMA_EXT  0x35
#define ATA_FLUSH_CACHE    0xE7
#define ATA_FLUSH_CACHE_EXT 0xEA
#define ATA_IDENTIFY       0xEC

/* Port memory: page 0 = command list (32 x 32 bytes, 1 KiB aligned) + received-FIS area at
 * 0x400 (256 bytes, 256-byte aligned); page 1 = the command table for slot 0: 128-byte header
 * (CFIS/ACMD) + 248 PRD entries = exactly 4096 bytes. */
#define AHCI_PRDT_MAX     248
#define AHCI_FIS_OFF      0x400
/* Per-command cap: 240 pages keeps an unaligned buffer within 241 PRDs. */
#define AHCI_MAX_CMD_BYTES (240u * 4096u)
#define AHCI_BOUNCE_PAGES 16      /* 64 KiB */

#define AHCI_IO_TIMEOUT_MS    10000
#define AHCI_FLUSH_TIMEOUT_MS 30000 /* ATA allows flushes to take a long time on HDDs */

struct ahci_hba {
    volatile uint8_t *abar;
    const struct pci_device *pci;
    uint32_t cap, pi;
    int idx;
};

struct ahci_port {
    struct block_device dev;
    struct ahci_hba *hba;
    volatile uint8_t *regs;
    int num;
    struct dma_buf mem;     /* 2 pages, see above */
    struct dma_buf bounce;
    int lba48, has_flush, has_flush_ext;
    int dead;
};

struct prd {
    uint32_t dba, dbau, reserved, dbc; /* dbc bits 21:0 = byte count - 1, bit 31 = IRQ */
};

static int ahci_disks;

static inline uint32_t hba_rd(struct ahci_hba *h, uint32_t off) { return mmio_read32((void *)(h->abar + off)); }
static inline void hba_wr(struct ahci_hba *h, uint32_t off, uint32_t v) { mmio_write32((void *)(h->abar + off), v); }
static inline uint32_t px_rd(struct ahci_port *p, uint32_t off) { return mmio_read32((void *)(p->regs + off)); }
static inline void px_wr(struct ahci_port *p, uint32_t off, uint32_t v) { mmio_write32((void *)(p->regs + off), v); }

static void ahci_delay_ms(uint64_t ms) { timer_udelay(ms * 1000); }

/* ---- Port state machine helpers ---- */

/* §10.1.2: clear ST, wait CR = 0 (500 ms); clear FRE, wait FR = 0 (500 ms). */
static int port_stop(struct ahci_port *p) {
    uint32_t cmd = px_rd(p, PX_CMD);
    if (cmd & CMD_ST) px_wr(p, PX_CMD, cmd & ~CMD_ST);
    if (storage_wait32(p->regs + PX_CMD, CMD_CR, 0, 500)) return BLK_ETIMEDOUT;
    cmd = px_rd(p, PX_CMD);
    if (cmd & CMD_FRE) px_wr(p, PX_CMD, cmd & ~CMD_FRE);
    if (storage_wait32(p->regs + PX_CMD, CMD_FR, 0, 500)) return BLK_ETIMEDOUT;
    return 0;
}

static int port_start(struct ahci_port *p) {
    /* ST may only be set while BSY/DRQ are clear (§3.3.7) and FRE is set. */
    if (storage_wait32(p->regs + PX_TFD, TFD_BSY | TFD_DRQ, 0, 1000)) return BLK_ETIMEDOUT;
    uint32_t cmd = px_rd(p, PX_CMD);
    px_wr(p, PX_CMD, cmd | CMD_FRE);
    px_wr(p, PX_CMD, px_rd(p, PX_CMD) | CMD_ST);
    return 0;
}

/* COMRESET (§10.4.2): DET=1 for >= 1 ms, then DET=0; IPM=3 forbids partial/slumber so the
 * link stays up while we poll. Waits up to timeout_ms for DET=3 (device + PHY established). */
static int port_comreset(struct ahci_port *p, uint64_t timeout_ms) {
    uint32_t sctl = px_rd(p, PX_SCTL) & ~0xFFFu;
    px_wr(p, PX_SCTL, sctl | 0x300 | 0x1);
    ahci_delay_ms(2);
    px_wr(p, PX_SCTL, sctl | 0x300);
    int r = storage_wait32(p->regs + PX_SSTS, 0xF, 3, timeout_ms);
    px_wr(p, PX_SERR, 0xFFFFFFFFu); /* incl. DIAG.X, which blocks PxTFD updates (§10.4.2) */
    return r;
}

static void port_log_error(struct ahci_port *p, const char *what, uint8_t cmd, uint64_t lba) {
    uint32_t tfd = px_rd(p, PX_TFD);
    kprintf("ahci: %s: %s (cmd 0x%02x lba %lu): TFD status 0x%02x error 0x%02x, SERR 0x%08x, "
            "IS 0x%08x, CI 0x%x\n", p->dev.name, what, cmd, (unsigned long)lba, tfd & 0xFF,
            (tfd >> 8) & 0xFF, px_rd(p, PX_SERR), px_rd(p, PX_IS), px_rd(p, PX_CI));
}

/* Non-queued error recovery, AHCI §6.2.2.1: stop the port (clears PxCI), clear errors, use
 * CLO or COMRESET if the device is still busy, restart. If even that fails the port is dead
 * and all further I/O fails immediately (never hang). */
static void port_recover(struct ahci_port *p) {
    int r = port_stop(p);
    px_wr(p, PX_SERR, 0xFFFFFFFFu);
    px_wr(p, PX_IS, 0xFFFFFFFFu);
    if (r == 0 && (px_rd(p, PX_TFD) & (TFD_BSY | TFD_DRQ))) {
        if (p->hba->cap & CAP_SCLO) {
            px_wr(p, PX_CMD, px_rd(p, PX_CMD) | CMD_CLO);
            if (storage_wait32(p->regs + PX_CMD, CMD_CLO, 0, 500)) r = BLK_ETIMEDOUT;
        } else {
            r = BLK_ETIMEDOUT;
        }
    }
    if (r || (px_rd(p, PX_TFD) & (TFD_BSY | TFD_DRQ))) {
        kprintf("ahci: %s: port did not idle, issuing COMRESET\n", p->dev.name);
        port_comreset(p, 1000);
        storage_wait32(p->regs + PX_TFD, TFD_BSY | TFD_DRQ, 0, 5000);
        px_wr(p, PX_SERR, 0xFFFFFFFFu);
        px_wr(p, PX_IS, 0xFFFFFFFFu);
    }
    if (port_start(p)) {
        kprintf("ahci: %s: port recovery failed, disabling the disk\n", p->dev.name);
        p->dead = 1;
    }
}

/* ---- Command issue (slot 0, polled) ---- */

static struct prd *cmd_prdt(struct ahci_port *p) {
    return (struct prd *)((uint8_t *)p->mem.virt + PAGE_SIZE + 0x80);
}

/* Issue the H2D register FIS in slot 0 with nprd PRDs already in the table. */
static int ahci_exec(struct ahci_port *p, uint8_t command, uint64_t lba, uint32_t count,
                     int write, int nprd, uint64_t timeout_ms) {
    if (p->dead) return BLK_EIO;
    uint8_t *ctab = (uint8_t *)p->mem.virt + PAGE_SIZE;
    uint8_t *fis = ctab;
    memset(fis, 0, 64);
    fis[0] = 0x27;            /* FIS type: register host-to-device */
    fis[1] = 0x80;            /* C = 1: this is a command */
    fis[2] = command;
    fis[4] = (uint8_t)lba;
    fis[5] = (uint8_t)(lba >> 8);
    fis[6] = (uint8_t)(lba >> 16);
    fis[7] = 0x40;            /* device: LBA mode */
    if (command == ATA_READ_DMA || command == ATA_WRITE_DMA)
        fis[7] |= (uint8_t)((lba >> 24) & 0x0F); /* LBA28: bits 27:24 in the device register */
    else
        fis[8] = (uint8_t)(lba >> 24);
    fis[9] = (uint8_t)(lba >> 32);
    fis[10] = (uint8_t)(lba >> 40);
    fis[12] = (uint8_t)count; /* 65536 (EXT) / 256 encode as 0 */
    fis[13] = (uint8_t)(count >> 8);

    uint32_t *hdr = (uint32_t *)p->mem.virt; /* command header for slot 0 */
    hdr[0] = 5u | (write ? (1u << 6) : 0) | ((uint32_t)nprd << 16); /* CFL = 5 dwords */
    hdr[1] = 0;                                                    /* PRDBC */
    uint64_t ctba = p->mem.phys + PAGE_SIZE;
    hdr[2] = (uint32_t)ctba;
    hdr[3] = (uint32_t)(ctba >> 32);

    if (storage_wait32(p->regs + PX_TFD, TFD_BSY | TFD_DRQ, 0, 1000)) {
        port_log_error(p, "device busy before command", command, lba);
        port_recover(p);
        if (p->dead) return BLK_EIO;
    }
    px_wr(p, PX_IS, 0xFFFFFFFFu);
    __asm__ volatile("mfence" ::: "memory"); /* table/FIS writes visible before the doorbell */
    px_wr(p, PX_CI, 1);

    struct storage_deadline dl;
    storage_deadline_start(&dl, timeout_ms);
    int err = 0;
    for (;;) {
        uint32_t is = px_rd(p, PX_IS);
        if (is & IS_FATAL) { err = BLK_EIO; break; }
        if (!(px_rd(p, PX_CI) & 1)) break;
        if (storage_deadline_expired(&dl)) {
            err = (px_rd(p, PX_CI) & 1) ? BLK_ETIMEDOUT : 0;
            break;
        }
    }
    __asm__ volatile("" ::: "memory");
    if (!err && (px_rd(p, PX_TFD) & TFD_ERR)) err = BLK_EIO;
    if (err) {
        port_log_error(p, err == BLK_ETIMEDOUT ? "command timed out" : "command failed",
                       command, lba);
        port_recover(p);
        return err;
    }
    return 0;
}

/* Fill the PRDT from a virtual buffer. Returns the number of PRDs, 0 if the buffer cannot be
 * used directly (odd address, unmapped page, page above 4 GiB without S64A, too many PRDs). */
static int build_prdt(struct ahci_port *p, const void *buf, uint32_t bytes) {
    if ((uint64_t)buf & 1) return 0; /* DBA bit 0 is reserved: word alignment required */
    struct prd *prdt = cmd_prdt(p);
    int s64 = (p->hba->cap & CAP_S64A) != 0;
    uint64_t va = (uint64_t)buf;
    int n = 0;
    while (bytes) {
        uint32_t len = (uint32_t)(PAGE_SIZE - (va & (PAGE_SIZE - 1)));
        if (len > bytes) len = bytes;
        uint64_t pa = dma_virt_to_phys((const void *)va);
        if (!pa) return 0;
        if (!s64 && pa + len > (1ULL << 32)) return 0;
        /* Merge with the previous PRD if physically contiguous (max 4 MiB per PRD). */
        if (n && ((uint64_t)prdt[n - 1].dbau << 32 | prdt[n - 1].dba) +
                         (prdt[n - 1].dbc & 0x3FFFFF) + 1 == pa &&
            (prdt[n - 1].dbc & 0x3FFFFF) + 1 + len <= (4u << 20)) {
            prdt[n - 1].dbc += len;
        } else {
            if (n == AHCI_PRDT_MAX) return 0;
            prdt[n].dba = (uint32_t)pa;
            prdt[n].dbau = (uint32_t)(pa >> 32);
            prdt[n].reserved = 0;
            prdt[n].dbc = len - 1; /* byte count is even: offsets and lengths are even */
            n++;
        }
        va += len;
        bytes -= len;
    }
    return n;
}

static int ahci_rw(struct ahci_port *p, uint64_t lba, uint32_t count, void *buf, int write) {
    uint32_t ss = p->dev.sector_size;
    uint32_t max = AHCI_MAX_CMD_BYTES / ss;
    uint32_t limit = p->lba48 ? 65536 : 256;
    if (max > limit) max = limit;
    uint8_t cmd = write ? (p->lba48 ? ATA_WRITE_DMA_EXT : ATA_WRITE_DMA)
                        : (p->lba48 ? ATA_READ_DMA_EXT : ATA_READ_DMA);
    if (!p->lba48 && lba + count > (1ULL << 28)) return BLK_ERANGE;
    uint8_t *b = buf;
    while (count) {
        uint32_t n = count < max ? count : max;
        int nprd = build_prdt(p, b, n * ss);
        int bounced = 0;
        if (!nprd) {
            /* Bounce: one contiguous PRD from the port's own DMA buffer. */
            uint32_t bmax = (uint32_t)(p->bounce.pages * PAGE_SIZE) / ss;
            if (!bmax) return BLK_EINVAL;
            if (n > bmax) n = bmax;
            if (write) memcpy(p->bounce.virt, b, (size_t)n * ss);
            struct prd *prdt = cmd_prdt(p);
            prdt[0].dba = (uint32_t)p->bounce.phys;
            prdt[0].dbau = (uint32_t)(p->bounce.phys >> 32);
            prdt[0].reserved = 0;
            prdt[0].dbc = n * ss - 1;
            nprd = 1;
            bounced = 1;
        }
        int r = ahci_exec(p, cmd, lba, n, write, nprd, AHCI_IO_TIMEOUT_MS);
        if (r) return r;
        uint32_t done = ((uint32_t *)p->mem.virt)[1]; /* PRDBC: bytes actually transferred */
        if (done != n * ss) {
            kprintf("ahci: %s: short transfer at lba %lu: %u of %u bytes\n", p->dev.name,
                    (unsigned long)lba, done, n * ss);
            return BLK_EIO;
        }
        if (bounced && !write) memcpy(b, p->bounce.virt, (size_t)n * ss);
        lba += n;
        count -= n;
        b += (size_t)n * ss;
    }
    return 0;
}

static int ahci_read(struct block_device *dev, uint64_t lba, uint32_t count, void *buf) {
    if (lba > dev->sector_count || count > dev->sector_count - lba) return BLK_ERANGE;
    return ahci_rw(dev->ctx, lba, count, buf, 0);
}

static int ahci_write(struct block_device *dev, uint64_t lba, uint32_t count, const void *buf) {
    if (lba > dev->sector_count || count > dev->sector_count - lba) return BLK_ERANGE;
    return ahci_rw(dev->ctx, lba, count, (void *)buf, 1);
}

static int ahci_flush(struct block_device *dev) {
    struct ahci_port *p = dev->ctx;
    if (p->has_flush_ext) return ahci_exec(p, ATA_FLUSH_CACHE_EXT, 0, 0, 0, 0, AHCI_FLUSH_TIMEOUT_MS);
    if (p->has_flush) return ahci_exec(p, ATA_FLUSH_CACHE, 0, 0, 0, 0, AHCI_FLUSH_TIMEOUT_MS);
    return 0;
}

static const struct block_ops ahci_ops = { ahci_read, ahci_write, ahci_flush };

/* ---- IDENTIFY DEVICE (ACS-3 §7.12.7) ---- */

static void ata_string(char *out, const uint16_t *w, int words) {
    int n = 0;
    for (int i = 0; i < words; i++) {
        out[n++] = (char)(w[i] >> 8);   /* ATA strings: two chars per word, swapped */
        out[n++] = (char)(w[i] & 0xFF);
    }
    out[n] = 0;
    while (n > 0 && (out[n - 1] == ' ' || out[n - 1] == 0)) out[--n] = 0;
    int s = 0;
    while (out[s] == ' ') s++;
    if (s) memmove(out, out + s, (size_t)(n - s + 1));
}

static int port_identify(struct ahci_port *p) {
    uint16_t *id = p->bounce.virt;
    struct prd *prdt = cmd_prdt(p);
    prdt[0].dba = (uint32_t)p->bounce.phys;
    prdt[0].dbau = (uint32_t)(p->bounce.phys >> 32);
    prdt[0].reserved = 0;
    prdt[0].dbc = 512 - 1;
    memset(id, 0, 512);
    int r = ahci_exec(p, ATA_IDENTIFY, 0, 0, 0, 1, 5000);
    if (r) return r;

    char model[41], serial[21], fw[9];
    ata_string(model, id + 27, 20);
    ata_string(serial, id + 10, 10);
    ata_string(fw, id + 23, 4);
    strlcpy(p->dev.model, model, sizeof p->dev.model);

    p->lba48 = (id[83] & (1u << 10)) != 0;
    uint64_t sectors = p->lba48 ? ((uint64_t)id[100] | (uint64_t)id[101] << 16 |
                                   (uint64_t)id[102] << 32 | (uint64_t)id[103] << 48)
                                : ((uint64_t)id[60] | (uint64_t)id[61] << 16);
    if (p->lba48 && !sectors) sectors = (uint64_t)id[60] | (uint64_t)id[61] << 16;
    /* Word 106: bits 15:14 = 01 means the word is valid. Bit 12: logical sector longer than
     * 256 words, size (in words) in 117-118 (4Kn). Bit 13: 2^(bits 3:0) logical sectors per
     * physical sector (512e drives report 4096-byte physical sectors this way). */
    uint32_t lss = 512, pss = 512;
    if ((id[106] & 0xC000) == 0x4000) {
        if (id[106] & (1u << 12)) {
            uint32_t words = (uint32_t)id[117] | (uint32_t)id[118] << 16;
            lss = words * 2;
        }
        if (id[106] & (1u << 13)) pss = lss << (id[106] & 0xF);
    }
    if (lss < 512 || lss > 65536 || (lss & (lss - 1))) {
        kprintf("ahci: %s: odd logical sector size %u, assuming 512\n", p->dev.name, lss);
        lss = pss = 512;
    }
    p->dev.sector_size = lss;
    p->dev.sector_count = sectors;
    p->has_flush = (id[83] & (1u << 12)) != 0 || (id[86] & (1u << 12)) != 0;
    p->has_flush_ext = p->lba48 && ((id[83] & (1u << 13)) != 0 || (id[86] & (1u << 13)) != 0);
    int wcache = (id[85] & (1u << 5)) != 0;
    kprintf("ahci: %s: \"%s\" serial \"%s\" fw \"%s\", %lu sectors, logical %u / physical %u "
            "bytes, %s, write cache %s, flush%s\n", p->dev.name, model, serial, fw,
            (unsigned long)sectors, lss, pss, p->lba48 ? "LBA48" : "LBA28",
            wcache ? "on" : "off", p->has_flush_ext ? " EXT" : p->has_flush ? "" : " unsupported");
    if (id[128] & (1u << 2))
        kprintf("ahci: %s: warning: ATA security is LOCKED (password set): I/O will fail\n",
                p->dev.name);
    if (!sectors) return BLK_EIO;
    return 0;
}

/* ---- Port bring-up ---- */

static void port_init(struct ahci_hba *h, int num) {
    struct ahci_port *p = kzalloc(sizeof *p);
    if (!p) return;
    p->hba = h;
    p->num = num;
    p->regs = h->abar + 0x100 + (uint32_t)num * 0x80;
    ksnprintf(p->dev.name, sizeof p->dev.name, "ahci%d.%d", h->idx, num); /* for logs only */
    int s64 = (h->cap & CAP_S64A) != 0;

    if (port_stop(p)) {
        /* A port that will not go idle needs an HBA reset (§10.4.3); we already did one. */
        kprintf("ahci: port %d: does not stop (CMD 0x%08x), skipped\n", num, px_rd(p, PX_CMD));
        goto fail;
    }
    if (dma_alloc(&p->mem, 2, !s64) || dma_alloc(&p->bounce, AHCI_BOUNCE_PAGES, !s64)) goto fail;
    px_wr(p, PX_CLB, (uint32_t)p->mem.phys);
    px_wr(p, PX_CLBU, (uint32_t)(p->mem.phys >> 32));
    px_wr(p, PX_FB, (uint32_t)(p->mem.phys + AHCI_FIS_OFF));
    px_wr(p, PX_FBU, (uint32_t)((p->mem.phys + AHCI_FIS_OFF) >> 32));
    px_wr(p, PX_IE, 0);
    px_wr(p, PX_SERR, 0xFFFFFFFFu);
    px_wr(p, PX_IS, 0xFFFFFFFFu);

    uint32_t cmd = px_rd(p, PX_CMD) | CMD_FRE;
    if (h->cap & CAP_SSS) cmd |= CMD_SUD;  /* staggered spin-up: spin this device up now */
    if (cmd & CMD_CPD) cmd |= CMD_POD;     /* cold-presence capable: power the device */
    px_wr(p, PX_CMD, cmd);

    /* Link detection. A present device gets out of DET=0 within ~10 ms of COMRESET/OOB, so
     * 50 ms of DET=0 means an empty port (keeps the boot fast on 6-port ICH9). */
    struct storage_deadline dl;
    storage_deadline_start(&dl, 50);
    while ((px_rd(p, PX_SSTS) & 0xF) == 0 && !storage_deadline_expired(&dl)) {}
    uint32_t det = px_rd(p, PX_SSTS) & 0xF;
    if (det == 0) goto empty;
    if (det == 4) {
        kprintf("ahci: port %d: PHY offline (SCTL disabled), trying COMRESET\n", num);
        px_wr(p, PX_SCTL, px_rd(p, PX_SCTL) & ~0xFu);
    }
    if (storage_wait32(p->regs + PX_SSTS, 0xF, 3, 1000) && port_comreset(p, 1000)) {
        kprintf("ahci: port %d: device present but no link (SSTS 0x%x), skipped\n", num,
                px_rd(p, PX_SSTS));
        goto fail;
    }
    /* Wake the link from partial/slumber if it is power-managed. */
    if (((px_rd(p, PX_SSTS) >> 8) & 0xF) != 1)
        px_wr(p, PX_CMD, (px_rd(p, PX_CMD) & ~CMD_ICC_MASK) | CMD_ICC_ACTIVE);
    px_wr(p, PX_SERR, 0xFFFFFFFFu);

    /* Wait for the device's first D2H FIS (BSY clear). HDDs may still be spinning up. */
    if (storage_wait32(p->regs + PX_TFD, TFD_BSY | TFD_DRQ, 0, 5000)) {
        kprintf("ahci: port %d: device stays busy (TFD 0x%x), COMRESET\n", num, px_rd(p, PX_TFD));
        if (port_comreset(p, 1000) ||
            storage_wait32(p->regs + PX_TFD, TFD_BSY | TFD_DRQ, 0, 5000)) {
            kprintf("ahci: port %d: device not ready, skipped\n", num);
            goto fail;
        }
    }
    px_wr(p, PX_SERR, 0xFFFFFFFFu);
    px_wr(p, PX_IS, 0xFFFFFFFFu);

    uint32_t sig = px_rd(p, PX_SIG);
    if (sig != SIG_ATA) {
        const char *what = sig == SIG_ATAPI ? "ATAPI device (CD/DVD)"
                         : sig == SIG_SEMB  ? "enclosure management bridge"
                         : sig == SIG_PM    ? "port multiplier (unsupported)" : "unknown device";
        kprintf("ahci: port %d: %s, signature 0x%08x, skipped\n", num, what, sig);
        goto fail;
    }
    if (port_start(p)) {
        kprintf("ahci: port %d: cannot start the command engine, skipped\n", num);
        goto fail;
    }
    ksnprintf(p->dev.name, sizeof p->dev.name, "ahci%d", ahci_disks);
    if (port_identify(p)) {
        kprintf("ahci: port %d: IDENTIFY DEVICE failed, skipped\n", num);
        port_stop(p);
        goto fail;
    }
    p->dev.ops = &ahci_ops;
    p->dev.ctx = p;
    kprintf("ahci: controller %d port %d -> %s\n", h->idx, num, p->dev.name);
    if (block_register(&p->dev)) {
        port_stop(p);
        goto fail;
    }
    ahci_disks++;
    block_scan_partitions(&p->dev);
    return;

empty:
    kprintf("ahci: port %d: no device\n", num);
fail:
    /* Only give the memory back once the port is idle; otherwise leak it (the HBA might still
     * DMA into it). port_stop on an already idle port returns at once. */
    if (port_stop(p) == 0) {
        dma_free(&p->mem);
        dma_free(&p->bounce);
    }
    kfree(p);
}

/* BIOS/OS handoff, AHCI §10.6.3. */
static void ahci_handoff(struct ahci_hba *h) {
    if (!(hba_rd(h, HBA_CAP2) & CAP2_BOH)) return;
    uint32_t bohc = hba_rd(h, HBA_BOHC);
    if (!(bohc & BOHC_BOS)) return; /* firmware does not own it */
    hba_wr(h, HBA_BOHC, bohc | BOHC_OOS);
    ahci_delay_ms(25);
    uint64_t wait = (hba_rd(h, HBA_BOHC) & BOHC_BB) ? 2000 : 25; /* BIOS busy: >= 2 s */
    if (storage_wait32(h->abar + HBA_BOHC, BOHC_BOS, 0, wait))
        kprintf("ahci%d: firmware did not release the controller (BOHC 0x%x), taking it anyway\n",
                h->idx, hba_rd(h, HBA_BOHC));
    else
        kprintf("ahci%d: BIOS/OS handoff done\n", h->idx);
}

static void ahci_controller(const struct pci_device *d, int idx) {
    kprintf("ahci: controller %d at %02x:%02x.%x (%04x:%04x)\n", idx, d->bus, d->dev, d->func,
            d->vendor_id, d->device_id);
    uint64_t size = 0;
    int is_mmio = 0;
    uint64_t base = pci_bar(d, 5, &size, &is_mmio);
    if (!base || !is_mmio) {
        kprintf("ahci: controller %d: BAR5 (ABAR) missing or not MMIO, skipped\n", idx);
        return;
    }
    /* Memory space + bus master; INTx disabled: we poll and INTx routing needs AML anyway. */
    uint16_t pcmd = pci_read16(d, 0x04);
    pci_write16(d, 0x04, (uint16_t)(pcmd | 0x0002 | 0x0004 | 0x0400));

    struct ahci_hba *h = kzalloc(sizeof *h);
    if (!h) return;
    h->pci = d;
    h->idx = idx;
    if (size < 0x1100) size = 0x1100;
    h->abar = vmm_map_mmio(base, (size_t)size);
    if (!h->abar) { kfree(h); return; }

    ahci_handoff(h);
    uint32_t cap = hba_rd(h, HBA_CAP);
    hba_wr(h, HBA_GHC, hba_rd(h, HBA_GHC) | GHC_AE);
    /* CAP and PI contain HwInit/RWO bits that firmware writes once; some chipsets lose them
     * across an HBA reset (Linux: ahci_save/restore_initial_config). Save and restore. */
    uint32_t pi = hba_rd(h, HBA_PI);
    uint32_t vs = hba_rd(h, HBA_VS);
    hba_wr(h, HBA_GHC, hba_rd(h, HBA_GHC) | GHC_HR);
    if (storage_wait32(h->abar + HBA_GHC, GHC_HR, 0, 1000)) {
        kprintf("ahci: controller %d: HBA reset did not complete in 1 s, skipped\n", idx);
        return; /* the HBA is in an unknown state: do not touch it */
    }
    hba_wr(h, HBA_GHC, GHC_AE); /* HR cleared AE (unless CAP.SAM); IE stays 0: polling */
    if (hba_rd(h, HBA_CAP) != cap) hba_wr(h, HBA_CAP, cap);
    if (hba_rd(h, HBA_PI) != pi) hba_wr(h, HBA_PI, pi);
    h->cap = hba_rd(h, HBA_CAP);
    h->pi = hba_rd(h, HBA_PI);
    if (!h->pi) h->pi = pi;
    hba_wr(h, HBA_IS, 0xFFFFFFFFu);
    kprintf("ahci: controller %d: AHCI %x.%x, %u ports (PI 0x%x), %u slots, %s%s%s\n", idx,
            vs >> 16, (vs >> 8) & 0xFF, (h->cap & 0x1F) + 1, h->pi, ((h->cap >> 8) & 0x1F) + 1,
            (h->cap & CAP_S64A) ? "64-bit DMA" : "32-bit DMA",
            (h->cap & CAP_SSS) ? ", staggered spin-up" : "", (h->cap & CAP_SCLO) ? ", CLO" : "");

    for (int port = 0; port < 32; port++)
        if (h->pi & (1u << port)) port_init(h, port);
}

int ahci_init(void) {
    int before = ahci_disks, n = 0;
    const struct pci_device *d;
    for (int i = 0; (d = pci_find_class(0x01, 0x06, 0x01, i)) != NULL; i++, n++)
        ahci_controller(d, i);
    if (!n) {
        kprintf("ahci: no AHCI controller (PCI class 01.06.01)\n");
        if (pci_find_class(0x01, 0x01, -1, 0))
            kprintf("ahci: hint: an IDE-mode SATA controller exists; select AHCI in firmware setup\n");
    }
    kprintf("ahci: %d disk(s)\n", ahci_disks - before);
    return ahci_disks - before;
}
