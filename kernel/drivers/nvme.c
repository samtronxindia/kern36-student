/* NVMe (NVM Express base spec 1.4 / 2.0) driver: polled, one admin queue pair and one I/O
 * queue pair per controller, synchronous.
 *
 * Per controller (PCI class 01.08.02): D0 via PCI power management, memory + bus-master enable,
 * INTx off, BAR0 mapping, CAP checks (MQES, DSTRD, CSS, MPSMIN, TO), disable (CC.EN=0, wait
 * CSTS.RDY=0), admin queues, enable (wait CSTS.RDY=1, bounded by CAP.TO), INTMS = all masked,
 * IDENTIFY controller (model/serial/firmware/MDTS), power state PS0, Number of Queues,
 * one I/O CQ+SQ, then the active namespace list and IDENTIFY namespace for each; namespaces
 * are registered as "nvme<c>n<nsid>" and their partitions scanned.
 *
 * I/O: READ/WRITE/FLUSH with PRP1/PRP2/PRP lists built from the caller's physical pages
 * (transfer per command <= min(MDTS, 1 MiB) and <= 65536 blocks; one PRP list page per
 * queue). Buffers that are not dword aligned (a PRP requirement) go through a bounce buffer.
 * Completion: phase-tag polling with bounded timeouts; on a timeout the controller is disabled
 * (which aborts outstanding DMA) and marked dead so nothing can hang or scribble later. */
#include <kernel/block.h>
#include <kernel/io.h>
#include <kernel/mm.h>
#include <kernel/pci.h>
#include <kernel/printk.h>
#include <kernel/storage.h>
#include <kernel/string.h>
#include <kernel/timer.h>

/* Controller registers (NVMe base §3.1) */
#define NVME_CAP    0x00
#define NVME_VS     0x08
#define NVME_INTMS  0x0C
#define NVME_INTMC  0x10
#define NVME_CC     0x14
#define NVME_CSTS   0x1C
#define NVME_AQA    0x24
#define NVME_ASQ    0x28
#define NVME_ACQ    0x30
#define NVME_DB     0x1000

#define CC_EN         (1u << 0)
#define CC_CSS_NVM    (0u << 4)
#define CC_MPS_4K     (0u << 7)
#define CC_AMS_RR     (0u << 11)
#define CC_IOSQES     (6u << 16)  /* 2^6 = 64-byte SQ entries */
#define CC_IOCQES     (4u << 20)  /* 2^4 = 16-byte CQ entries */
#define CSTS_RDY      (1u << 0)
#define CSTS_CFS      (1u << 1)

/* Admin opcodes */
#define ADM_CREATE_SQ   0x01
#define ADM_CREATE_CQ   0x05
#define ADM_IDENTIFY    0x06
#define ADM_SET_FEAT    0x09
#define ADM_GET_FEAT    0x0A
/* NVM opcodes */
#define NVM_FLUSH 0x00
#define NVM_WRITE 0x01
#define NVM_READ  0x02

#define FEAT_POWER_MGMT 0x02
#define FEAT_NUM_QUEUES 0x07

#define NVME_QDEPTH       64      /* entries per queue (capped by CAP.MQES + 1) */
#define NVME_MAX_XFER     (1u << 20)
#define NVME_BOUNCE_PAGES 16      /* 64 KiB */
#define NVME_IO_TIMEOUT_MS    10000
#define NVME_ADMIN_TIMEOUT_MS 5000
#define NVME_MAX_NS       8

struct nvme_queue {
    struct dma_buf sq, cq;
    uint16_t qid, size, sq_tail, cq_head, cid;
    uint8_t phase;
    volatile uint32_t *sq_db, *cq_db;
};

struct nvme_ctrl {
    volatile uint8_t *bar;
    const struct pci_device *pci;
    uint64_t cap;
    uint32_t dstride;          /* bytes between doorbells: 4 << CAP.DSTRD */
    uint64_t ready_timeout_ms; /* CAP.TO * 500 ms */
    struct nvme_queue admin, io;
    struct dma_buf prp_list;   /* one page: 512 entries, used by the (single) I/O queue */
    struct dma_buf bounce;
    struct dma_buf ident;      /* 4 KiB identify / scratch buffer */
    uint32_t max_xfer;         /* bytes per command */
    int idx, dead;
    char model[41];
};

struct nvme_ns {
    struct block_device dev;
    struct nvme_ctrl *c;
    uint32_t nsid;
};

static int nvme_ctrls, nvme_disks;

static inline uint32_t rd32(struct nvme_ctrl *c, uint32_t off) { return mmio_read32((void *)(c->bar + off)); }
static inline void wr32(struct nvme_ctrl *c, uint32_t off, uint32_t v) { mmio_write32((void *)(c->bar + off), v); }
/* 64-bit registers written as two dwords (low first): allowed by §3.1 and safe on hosts whose
 * MMIO path splits qword accesses. */
static inline uint64_t rd64(struct nvme_ctrl *c, uint32_t off) {
    return (uint64_t)rd32(c, off) | (uint64_t)rd32(c, off + 4) << 32;
}
static inline void wr64(struct nvme_ctrl *c, uint32_t off, uint64_t v) {
    wr32(c, off, (uint32_t)v);
    wr32(c, off + 4, (uint32_t)(v >> 32));
}

/* Status field decoding (NVMe base §4.6.1.2). */
static const char *nvme_status_str(unsigned sct, unsigned sc) {
    if (sct == 0) {
        switch (sc) {
        case 0x01: return "invalid command opcode";
        case 0x02: return "invalid field in command";
        case 0x03: return "command ID conflict";
        case 0x04: return "data transfer error";
        case 0x05: return "aborted: power loss notification";
        case 0x06: return "internal error";
        case 0x07: return "command abort requested";
        case 0x08: return "aborted: SQ deletion";
        case 0x0A: return "invalid fused command";
        case 0x0B: return "invalid namespace or format";
        case 0x0C: return "command sequence error";
        case 0x0D: return "invalid SGL segment descriptor";
        case 0x13: return "invalid PRP offset";
        case 0x15: return "operation denied";
        case 0x1D: return "namespace is write protected";
        case 0x80: return "LBA out of range";
        case 0x81: return "capacity exceeded";
        case 0x82: return "namespace not ready";
        default: return "generic error";
        }
    }
    if (sct == 1) {
        switch (sc) {
        case 0x00: return "completion queue invalid";
        case 0x01: return "invalid queue identifier";
        case 0x02: return "invalid queue size";
        case 0x08: return "invalid interrupt vector";
        case 0x0B: return "invalid namespace format";
        default: return "command specific error";
        }
    }
    if (sct == 2) {
        switch (sc) {
        case 0x80: return "write fault";
        case 0x81: return "unrecovered read error";
        case 0x82: return "end-to-end guard check error";
        case 0x85: return "compare failure";
        case 0x86: return "access denied";
        case 0x87: return "deallocated or unwritten logical block";
        default: return "media/data integrity error";
        }
    }
    if (sct == 3) return "path related error";
    if (sct == 7) return "vendor specific error";
    return "reserved status type";
}

/* Disable the controller: clear CC.EN and wait for CSTS.RDY=0. If the controller is in the
 * middle of enabling (EN=1, RDY=0) wait for RDY=1 first: §3.5.2 forbids clearing EN then. */
static int nvme_disable(struct nvme_ctrl *c) {
    uint32_t cc = rd32(c, NVME_CC);
    if ((cc & CC_EN) && !(rd32(c, NVME_CSTS) & CSTS_RDY))
        storage_wait32(c->bar + NVME_CSTS, CSTS_RDY, CSTS_RDY, c->ready_timeout_ms);
    wr32(c, NVME_CC, cc & ~CC_EN);
    return storage_wait32(c->bar + NVME_CSTS, CSTS_RDY, 0, c->ready_timeout_ms);
}

static void nvme_kill(struct nvme_ctrl *c, const char *why) {
    kprintf("nvme%d: %s: disabling the controller (CSTS 0x%x); its disks now fail with EIO\n",
            c->idx, why, rd32(c, NVME_CSTS));
    c->dead = 1;
    nvme_disable(c); /* stops all DMA; queue memory is then leaked on purpose */
}

/* Submit one command and poll for its completion. cmd: 16 dwords, CID is filled in here. */
static int nvme_submit(struct nvme_ctrl *c, struct nvme_queue *q, uint32_t cmd[16],
                       uint64_t timeout_ms, uint32_t *result) {
    if (c->dead) return BLK_EIO;
    uint16_t cid = q->cid++;
    cmd[0] = (cmd[0] & 0xFFFF) | ((uint32_t)cid << 16);
    memcpy((uint8_t *)q->sq.virt + (size_t)q->sq_tail * 64, cmd, 64);
    q->sq_tail = (uint16_t)((q->sq_tail + 1) % q->size);
    __asm__ volatile("mfence" ::: "memory"); /* SQ entry in memory before the doorbell */
    mmio_write32((void *)q->sq_db, q->sq_tail);

    volatile uint32_t *cqe = (volatile uint32_t *)((uint8_t *)q->cq.virt + (size_t)q->cq_head * 16);
    struct storage_deadline dl;
    storage_deadline_start(&dl, timeout_ms);
    uint32_t dw3;
    for (;;) {
        dw3 = cqe[3];
        if (((dw3 >> 16) & 1) == q->phase) break;   /* phase tag flipped: new entry */
        if (storage_deadline_expired(&dl)) {
            dw3 = cqe[3];
            if (((dw3 >> 16) & 1) == q->phase) break;
            kprintf("nvme%d: queue %u: command 0x%02x (cid %u) timed out after %lu ms\n", c->idx,
                    q->qid, cmd[0] & 0xFF, cid, (unsigned long)timeout_ms);
            nvme_kill(c, "command timeout");
            return BLK_ETIMEDOUT;
        }
    }
    __asm__ volatile("" ::: "memory");
    uint32_t dw0 = cqe[0];
    q->cq_head = (uint16_t)(q->cq_head + 1);
    if (q->cq_head == q->size) { q->cq_head = 0; q->phase ^= 1; }
    mmio_write32((void *)q->cq_db, q->cq_head);
    if ((dw3 & 0xFFFF) != cid) {
        kprintf("nvme%d: queue %u: completion for cid %u, expected %u\n", c->idx, q->qid,
                dw3 & 0xFFFF, cid);
        nvme_kill(c, "completion queue out of sync");
        return BLK_EIO;
    }
    if (result) *result = dw0;
    unsigned status = (dw3 >> 17) & 0x7FFF;
    unsigned sc = status & 0xFF, sct = (status >> 8) & 7;
    if (sc || sct) {
        kprintf("nvme%d: queue %u: command 0x%02x failed: %s (SCT %u SC 0x%02x%s)\n", c->idx,
                q->qid, cmd[0] & 0xFF, nvme_status_str(sct, sc), sct, sc,
                (status & 0x4000) ? ", do not retry" : "");
        return BLK_EIO;
    }
    return 0;
}

static int queue_alloc(struct nvme_ctrl *c, struct nvme_queue *q, uint16_t qid, uint16_t size) {
    q->qid = qid;
    q->size = size;
    q->sq_tail = q->cq_head = q->cid = 0;
    q->phase = 1; /* the first pass expects P = 1 (queue memory starts zeroed) */
    if (dma_alloc(&q->sq, PAGE_ALIGN_UP((uint64_t)size * 64) / PAGE_SIZE, 0) ||
        dma_alloc(&q->cq, PAGE_ALIGN_UP((uint64_t)size * 16) / PAGE_SIZE, 0))
        return BLK_ENOMEM;
    q->sq_db = (volatile uint32_t *)(c->bar + NVME_DB + (2u * qid) * c->dstride);
    q->cq_db = (volatile uint32_t *)(c->bar + NVME_DB + (2u * qid + 1) * c->dstride);
    return 0;
}

/* PRP setup (§4.3): PRP1 = first byte (any dword-aligned offset), PRP2 = second page, or a
 * PRP list of the remaining page addresses when the transfer touches more than two pages. */
static int build_prps(struct nvme_ctrl *c, const void *buf, uint32_t bytes, uint64_t *prp1,
                      uint64_t *prp2) {
    uint64_t va = (uint64_t)buf;
    if (va & 3) return 0;
    *prp1 = dma_virt_to_phys(buf);
    *prp2 = 0;
    if (!*prp1) return 0;
    uint32_t first = (uint32_t)(PAGE_SIZE - (va & (PAGE_SIZE - 1)));
    if (bytes <= first) return 1;
    uint64_t next = va + first;
    uint32_t pages = (uint32_t)((bytes - first + PAGE_SIZE - 1) / PAGE_SIZE);
    if (pages == 1) {
        *prp2 = dma_virt_to_phys((const void *)next);
        return *prp2 != 0;
    }
    if (pages > PAGE_SIZE / 8) return 0; /* one list page only (max_xfer keeps us below) */
    uint64_t *list = c->prp_list.virt;
    for (uint32_t i = 0; i < pages; i++) {
        list[i] = dma_virt_to_phys((const void *)(next + (uint64_t)i * PAGE_SIZE));
        if (!list[i]) return 0;
    }
    *prp2 = c->prp_list.phys;
    return 1;
}

static int nvme_rw(struct nvme_ns *ns, uint64_t lba, uint32_t count, void *buf, int write) {
    struct nvme_ctrl *c = ns->c;
    if (c->dead) return BLK_EIO;
    uint32_t ss = ns->dev.sector_size;
    uint32_t max = c->max_xfer / ss;
    if (max > 65536) max = 65536;
    if (!max) return BLK_EINVAL;
    uint8_t *b = buf;
    while (count) {
        uint32_t n = count < max ? count : max;
        uint64_t prp1, prp2;
        int bounced = 0;
        if (!build_prps(c, b, n * ss, &prp1, &prp2)) {
            uint32_t bmax = (uint32_t)(c->bounce.pages * PAGE_SIZE) / ss;
            if (n > bmax) n = bmax;
            if (!n) return BLK_EINVAL;
            if (write) memcpy(c->bounce.virt, b, (size_t)n * ss);
            if (!build_prps(c, c->bounce.virt, n * ss, &prp1, &prp2)) return BLK_EIO;
            bounced = 1;
        }
        uint32_t cmd[16] = { 0 };
        cmd[0] = write ? NVM_WRITE : NVM_READ;
        cmd[1] = ns->nsid;
        cmd[6] = (uint32_t)prp1;
        cmd[7] = (uint32_t)(prp1 >> 32);
        cmd[8] = (uint32_t)prp2;
        cmd[9] = (uint32_t)(prp2 >> 32);
        cmd[10] = (uint32_t)lba;
        cmd[11] = (uint32_t)(lba >> 32);
        cmd[12] = (n - 1) & 0xFFFF; /* NLB is 0's based */
        int r = nvme_submit(c, &c->io, cmd, NVME_IO_TIMEOUT_MS, NULL);
        if (r) {
            kprintf("nvme: %s: %s of %u blocks at lba %lu failed\n", ns->dev.name,
                    write ? "write" : "read", n, (unsigned long)lba);
            return r;
        }
        if (bounced && !write) memcpy(b, c->bounce.virt, (size_t)n * ss);
        lba += n;
        count -= n;
        b += (size_t)n * ss;
    }
    return 0;
}

static int nvme_read(struct block_device *dev, uint64_t lba, uint32_t count, void *buf) {
    if (lba > dev->sector_count || count > dev->sector_count - lba) return BLK_ERANGE;
    return nvme_rw(dev->ctx, lba, count, buf, 0);
}

static int nvme_write(struct block_device *dev, uint64_t lba, uint32_t count, const void *buf) {
    if (lba > dev->sector_count || count > dev->sector_count - lba) return BLK_ERANGE;
    return nvme_rw(dev->ctx, lba, count, (void *)buf, 1);
}

static int nvme_flush(struct block_device *dev) {
    struct nvme_ns *ns = dev->ctx;
    uint32_t cmd[16] = { 0 };
    cmd[0] = NVM_FLUSH;
    cmd[1] = ns->nsid;
    return nvme_submit(ns->c, &ns->c->io, cmd, 30000, NULL);
}

static const struct block_ops nvme_ops = { nvme_read, nvme_write, nvme_flush };

static int nvme_identify(struct nvme_ctrl *c, uint32_t cns, uint32_t nsid) {
    uint32_t cmd[16] = { 0 };
    cmd[0] = ADM_IDENTIFY;
    cmd[1] = nsid;
    cmd[6] = (uint32_t)c->ident.phys;
    cmd[7] = (uint32_t)(c->ident.phys >> 32);
    cmd[10] = cns;
    memset(c->ident.virt, 0, PAGE_SIZE);
    return nvme_submit(c, &c->admin, cmd, NVME_ADMIN_TIMEOUT_MS, NULL);
}

static int nvme_feature(struct nvme_ctrl *c, int set, uint32_t fid, uint32_t val, uint32_t *res) {
    uint32_t cmd[16] = { 0 };
    cmd[0] = set ? ADM_SET_FEAT : ADM_GET_FEAT;
    cmd[10] = fid;
    cmd[11] = val;
    return nvme_submit(c, &c->admin, cmd, NVME_ADMIN_TIMEOUT_MS, res);
}

static void copy_id_string(char *out, const uint8_t *in, int len) {
    int n = 0;
    for (int i = 0; i < len; i++) out[n++] = (in[i] >= 0x20 && in[i] < 0x7F) ? (char)in[i] : ' ';
    out[n] = 0;
    while (n > 0 && out[n - 1] == ' ') out[--n] = 0;
}

static void nvme_namespace(struct nvme_ctrl *c, uint32_t nsid) {
    if (nvme_identify(c, 0, nsid)) return;
    const uint8_t *id = c->ident.virt;
    uint64_t nsze;
    memcpy(&nsze, id + 0, 8);
    if (!nsze) return; /* inactive namespace */
    uint8_t nlbaf = id[25], flbas = id[26];
    unsigned fmt = flbas & 0xF;
    if (nlbaf >= 16) fmt |= (unsigned)((flbas >> 5) & 3) << 4; /* NVMe 2.0: up to 64 formats */
    if (fmt > nlbaf || fmt >= 64) {
        kprintf("nvme%d: namespace %u: bad FLBAS %u, skipped\n", c->idx, nsid, flbas);
        return;
    }
    uint32_t lbaf;
    memcpy(&lbaf, id + 128 + 4 * fmt, 4);
    uint32_t ms = lbaf & 0xFFFF, lbads = (lbaf >> 16) & 0xFF;
    if (lbads < 9 || lbads > 16) {
        kprintf("nvme%d: namespace %u: unsupported LBA size 2^%u, skipped\n", c->idx, nsid, lbads);
        return;
    }
    if (ms) {
        kprintf("nvme%d: namespace %u: %u bytes of metadata per LBA unsupported, skipped\n",
                c->idx, nsid, ms);
        return;
    }
    struct nvme_ns *ns = kzalloc(sizeof *ns);
    if (!ns) return;
    ns->c = c;
    ns->nsid = nsid;
    ksnprintf(ns->dev.name, sizeof ns->dev.name, "nvme%dn%u", c->idx, nsid);
    ns->dev.sector_size = 1u << lbads;
    ns->dev.sector_count = nsze;
    ns->dev.ops = &nvme_ops;
    ns->dev.ctx = ns;
    ns->dev.read_only = (id[99] & 1) != 0; /* NSATTR: write protected */
    strlcpy(ns->dev.model, c->model, sizeof ns->dev.model);
    kprintf("nvme%d: namespace %u: %lu blocks of %u bytes (LBA format %u of %u)%s\n", c->idx,
            nsid, (unsigned long)nsze, ns->dev.sector_size, fmt, nlbaf + 1,
            ns->dev.read_only ? ", write protected" : "");
    if (block_register(&ns->dev)) { kfree(ns); return; }
    nvme_disks++;
    block_scan_partitions(&ns->dev);
}

/* PCI power management (PCI PM 1.2): a laptop SSD left in D3hot must be brought to D0. */
static void pci_set_d0(const struct pci_device *d, int idx) {
    if (!(pci_read16(d, 0x06) & (1u << 4))) return; /* no capability list */
    uint8_t ptr = pci_read8(d, 0x34) & 0xFC;
    for (int guard = 0; ptr && guard < 48; guard++) {
        if (pci_read8(d, ptr) == 0x01) {
            uint16_t pmcsr = pci_read16(d, (uint16_t)(ptr + 4));
            if (pmcsr & 3) {
                kprintf("nvme%d: PCI function in D%u, switching to D0\n", idx, pmcsr & 3);
                pci_write16(d, (uint16_t)(ptr + 4), (uint16_t)(pmcsr & ~3u));
                timer_udelay(10000); /* D3hot -> D0 recovery time: 10 ms */
            }
            return;
        }
        ptr = pci_read8(d, (uint16_t)(ptr + 1)) & 0xFC;
    }
}

static int nvme_controller(const struct pci_device *d) {
    int idx = nvme_ctrls;
    kprintf("nvme%d: controller at %02x:%02x.%x (%04x:%04x)\n", idx, d->bus, d->dev, d->func,
            d->vendor_id, d->device_id);
    pci_set_d0(d, idx);
    uint64_t size = 0;
    int is_mmio = 0;
    uint64_t base = pci_bar(d, 0, &size, &is_mmio);
    if (!base || !is_mmio) {
        kprintf("nvme%d: BAR0 missing or not MMIO, skipped\n", idx);
        return 0;
    }
    uint16_t pcmd = pci_read16(d, 0x04);
    pci_write16(d, 0x04, (uint16_t)(pcmd | 0x0002 | 0x0004 | 0x0400)); /* mem, master, no INTx */

    struct nvme_ctrl *c = kzalloc(sizeof *c);
    if (!c) return 0;
    c->pci = d;
    c->idx = idx;
    if (size < 0x2000) size = 0x2000;
    c->bar = vmm_map_mmio(base, (size_t)size);
    if (!c->bar) { kfree(c); return 0; }

    c->cap = rd64(c, NVME_CAP);
    uint32_t vs = rd32(c, NVME_VS);
    if (c->cap == ~0ULL) {
        kprintf("nvme%d: registers read all-ones (device powered off?), skipped\n", idx);
        return 0;
    }
    unsigned mqes = (unsigned)(c->cap & 0xFFFF) + 1;
    unsigned dstrd = (unsigned)(c->cap >> 32) & 0xF;
    unsigned to = (unsigned)(c->cap >> 24) & 0xFF;
    unsigned css = (unsigned)(c->cap >> 37) & 0xFF;
    unsigned mpsmin = (unsigned)(c->cap >> 48) & 0xF, mpsmax = (unsigned)(c->cap >> 52) & 0xF;
    c->dstride = 4u << dstrd;
    c->ready_timeout_ms = (to ? to : 1) * 500ULL;
    if (c->ready_timeout_ms > 30000) c->ready_timeout_ms = 30000; /* never hang the boot */
    kprintf("nvme%d: NVMe %u.%u, MQES %u, DSTRD %u, timeout %u ms, CSS 0x%x, page 2^%u-2^%u\n",
            idx, vs >> 16, (vs >> 8) & 0xFF, mqes, dstrd, to * 500, css, 12 + mpsmin, 12 + mpsmax);
    if (!(css & 1)) {
        kprintf("nvme%d: NVM command set not supported, skipped\n", idx);
        return 0;
    }
    if (mpsmin > 0) {
        kprintf("nvme%d: minimum page size above 4 KiB unsupported, skipped\n", idx);
        return 0;
    }

    if (nvme_disable(c)) {
        kprintf("nvme%d: controller did not become disabled (CSTS 0x%x), skipped\n", idx,
                rd32(c, NVME_CSTS));
        return 0;
    }
    uint16_t qsize = mqes < NVME_QDEPTH ? (uint16_t)mqes : NVME_QDEPTH;
    if (queue_alloc(c, &c->admin, 0, qsize) || dma_alloc(&c->ident, 1, 0) ||
        dma_alloc(&c->prp_list, 1, 0) || dma_alloc(&c->bounce, NVME_BOUNCE_PAGES, 0))
        return 0;
    wr32(c, NVME_AQA, ((uint32_t)(qsize - 1) << 16) | (uint32_t)(qsize - 1));
    wr64(c, NVME_ASQ, c->admin.sq.phys);
    wr64(c, NVME_ACQ, c->admin.cq.phys);
    wr32(c, NVME_CC, CC_CSS_NVM | CC_MPS_4K | CC_AMS_RR | CC_IOSQES | CC_IOCQES);
    wr32(c, NVME_CC, CC_CSS_NVM | CC_MPS_4K | CC_AMS_RR | CC_IOSQES | CC_IOCQES | CC_EN);
    if (storage_wait32(c->bar + NVME_CSTS, CSTS_RDY | CSTS_CFS, CSTS_RDY, c->ready_timeout_ms)) {
        kprintf("nvme%d: controller not ready after %lu ms (CSTS 0x%x), skipped\n", idx,
                (unsigned long)c->ready_timeout_ms, rd32(c, NVME_CSTS));
        nvme_disable(c);
        return 0;
    }
    wr32(c, NVME_INTMS, 0xFFFFFFFFu); /* polling: mask every pin/MSI vector */

    if (nvme_identify(c, 1, 0)) { nvme_kill(c, "IDENTIFY controller failed"); return 0; }
    const uint8_t *id = c->ident.virt;
    char serial[21], fw[9];
    copy_id_string(serial, id + 4, 20);
    copy_id_string(c->model, id + 24, 40);
    copy_id_string(fw, id + 64, 8);
    uint8_t mdts = id[77];
    uint32_t nn;
    memcpy(&nn, id + 516, 4);
    uint8_t vwc = id[525];
    c->max_xfer = NVME_MAX_XFER;
    if (mdts && mdts < 20 && (PAGE_SIZE << mdts) < c->max_xfer) /* MDTS: 2^n min pages */
        c->max_xfer = (uint32_t)(PAGE_SIZE << mdts);
    kprintf("nvme%d: \"%s\" serial \"%s\" fw \"%s\", %u namespace(s), MDTS %u (max %u KiB per "
            "command), volatile write cache %s\n", idx, c->model, serial, fw, nn, mdts,
            c->max_xfer >> 10, (vwc & 1) ? "present" : "absent");

    /* Power: report the current power state, request PS0 (full performance). APST, if the
     * firmware enabled it, may still move the drive to idle states autonomously; that is
     * transparent to commands. */
    uint32_t ps = 0;
    if (nvme_feature(c, 0, FEAT_POWER_MGMT, 0, &ps) == 0 && (ps & 0x1F)) {
        kprintf("nvme%d: in power state %u, switching to PS0\n", idx, ps & 0x1F);
        nvme_feature(c, 1, FEAT_POWER_MGMT, 0, NULL);
    }
    uint32_t nq = 0;
    if (nvme_feature(c, 1, FEAT_NUM_QUEUES, 0, &nq) == 0) /* ask for 1 SQ + 1 CQ (0's based) */
        kprintf("nvme%d: controller granted %u SQ / %u CQ\n", idx, (nq & 0xFFFF) + 1, (nq >> 16) + 1);

    if (queue_alloc(c, &c->io, 1, qsize)) return 0;
    uint32_t cmd[16] = { 0 };
    cmd[0] = ADM_CREATE_CQ;
    cmd[6] = (uint32_t)c->io.cq.phys;
    cmd[7] = (uint32_t)(c->io.cq.phys >> 32);
    cmd[10] = ((uint32_t)(qsize - 1) << 16) | 1;
    cmd[11] = 1; /* physically contiguous, interrupts disabled */
    if (nvme_submit(c, &c->admin, cmd, NVME_ADMIN_TIMEOUT_MS, NULL)) {
        nvme_kill(c, "cannot create the I/O completion queue");
        return 0;
    }
    memset(cmd, 0, sizeof cmd);
    cmd[0] = ADM_CREATE_SQ;
    cmd[6] = (uint32_t)c->io.sq.phys;
    cmd[7] = (uint32_t)(c->io.sq.phys >> 32);
    cmd[10] = ((uint32_t)(qsize - 1) << 16) | 1;
    cmd[11] = (1u << 16) | 1; /* CQID 1, physically contiguous, priority ignored (RR) */
    if (nvme_submit(c, &c->admin, cmd, NVME_ADMIN_TIMEOUT_MS, NULL)) {
        nvme_kill(c, "cannot create the I/O submission queue");
        return 0;
    }
    nvme_ctrls++;

    /* Active namespace list (CNS 2, NVMe >= 1.1); 1.0 controllers: probe 1..NN. */
    uint32_t list[NVME_MAX_NS];
    int count = 0;
    if (vs >= 0x10100 && nvme_identify(c, 2, 0) == 0) {
        const uint32_t *l = c->ident.virt;
        for (int i = 0; i < 1024 && l[i] && count < NVME_MAX_NS; i++) list[count++] = l[i];
    } else {
        for (uint32_t i = 1; i <= nn && count < NVME_MAX_NS; i++) list[count++] = i;
    }
    if (!count) kprintf("nvme%d: no active namespaces\n", idx);
    for (int i = 0; i < count; i++) nvme_namespace(c, list[i]);
    return 1;
}

int nvme_init(void) {
    int found = 0, before = nvme_disks;
    const struct pci_device *d;
    for (int i = 0; (d = pci_find_class(0x01, 0x08, 0x02, i)) != NULL; i++) {
        found++;
        nvme_controller(d);
    }
    if (!found) {
        kprintf("nvme: no NVMe controller (PCI class 01.08.02)\n");
        /* Intel RST / "Optane" / VMD mode: the SSD sits behind a RAID-class function. */
        for (int i = 0; (d = pci_find_class(0x01, 0x04, -1, i)) != NULL; i++)
            if (d->vendor_id == 0x8086)
                kprintf("nvme: hint: Intel RAID/RST/VMD controller %04x:%04x at %02x:%02x.%x hides "
                        "the NVMe SSD: set SATA Mode to AHCI in firmware setup (Acer: F2, Main tab;"
                        " Ctrl+S may reveal the option)\n", d->vendor_id, d->device_id, d->bus,
                        d->dev, d->func);
    }
    kprintf("nvme: %d controller(s), %d namespace(s)\n", nvme_ctrls, nvme_disks - before);
#ifdef STORAGE_SELFTEST
    storage_selftest();
#endif
    return nvme_disks - before;
}
