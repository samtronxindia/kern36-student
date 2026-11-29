/* USB mass storage: Bulk-Only Transport (USB Mass Storage Class Bulk-Only Transport 1.0,
 * "BOT") carrying SCSI commands (SPC-4 / SBC-3), registered as block devices "usb0",
 * "usb1", ... with partitions "usb0p1", ...
 *
 * Every SCSI command is three bulk transfers:
 *   1. Command Block Wrapper (CBW, 31 bytes, OUT): signature "USBC", a tag, the data length
 *      and direction, the LUN, and the SCSI command block (CDB);
 *   2. optional data stage (IN for READ, OUT for WRITE);
 *   3. Command Status Wrapper (CSW, 13 bytes, IN): signature "USBS", the same tag, the
 *      residue (bytes not transferred) and a status: 0 passed, 1 failed (ask REQUEST SENSE
 *      why), 2 phase error (the device is confused: reset recovery).
 * Error handling follows BOT 5.3 and 6.7: a STALL in the data stage is cleared and the CSW
 * is still read; a STALL on the CSW is cleared and the CSW read once more; anything else
 * (bad CSW, phase error, transport error, timeout) gets Reset Recovery: the class request
 * Bulk-Only Mass Storage Reset, then CLEAR_FEATURE(HALT) on both bulk endpoints.
 *
 * Data goes through one 64 KiB DMA buffer aligned to 64 KiB (so each data stage is a single
 * TRB); larger requests are split. All I/O is synchronous and polled, like AHCI and NVMe.
 *
 * Surprise removal: the block layer cannot unregister a device (a mounted filesystem and
 * open /dev nodes keep pointers to it), so the struct block_device stays registered for
 * ever, marked dead: every read/write/flush returns -EIO and the kernel carries on. When a
 * stick is plugged in again, a dead entry that nothing has mounted is reused (same name)
 * if it is the same stick with the same partition table, or if it had no partitions;
 * otherwise a new name is taken (the registry holds BLOCK_MAX_DEVICES devices). */
#include "usb_internal.h"
#include <kernel/block.h>
#include <kernel/io.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/storage.h>
#include <kernel/string.h>
#include <kernel/vfs.h>

#define CBW_SIG 0x43425355u
#define CSW_SIG 0x53425355u
#define MSC_BUF 65536u
#define DATA_TIMEOUT_MS 20000
#define CMD_TIMEOUT_MS 10000

struct msc {
    struct block_device bdev;         /* registered once, never freed */
    struct msc *next;
    int index, registered;
    struct usb_device *dev;           /* NULL once unplugged */
    struct usb_interface *intf;
    int in_dci, out_dci, ifnum, lun, maxlun;
    struct usb_dma buf, cmd;          /* data (64 KiB, aligned); CBW / CSW / sense / small replies */
    uint32_t tag;
    volatile int dead, io_active;
    int no_sync_cache;
    uint32_t block_size;
    uint64_t blocks;
    char vendor[9], product[17], ident[112];
    uint32_t ptsig;                   /* CRC32 of the first sectors: "same partition table" */
    uint64_t errors;
};

static struct msc *all_msc;
static int msc_count;

static inline void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static inline uint32_t get32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static inline uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static inline void put_be32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

static int gone(struct msc *m) { return m->dead || !m->dev || m->dev->gone || m->dev->hc->dead; }

/* Bulk-Only Mass Storage Reset + clear both halts (BOT 5.3.4). */
static void reset_recovery(struct msc *m) {
    if (gone(m)) return;
    kprintf("%s: Bulk-Only reset recovery\n", m->registered ? m->bdev.name : m->dev->path);
    usb_control(m->dev, USB_RT_CLASS | USB_RT_INTF, 0xFF, 0, (uint16_t)m->ifnum, NULL, 0, 5000);
    usb_clear_halt(m->dev, m->in_dci);
    usb_clear_halt(m->dev, m->out_dci);
}

/* One command. Returns 0 (passed), 1 (failed: check condition), or USB_E* (transport;
 * reset recovery already done). *moved = data bytes transferred. */
static int bot_cmd(struct msc *m, const uint8_t *cdb, int cdblen, int dir_in, uint32_t len,
                   uint32_t *moved, uint64_t timeout_ms) {
    struct usb_device *d = m->dev;
    uint32_t act = 0;
    if (moved) *moved = 0;
    if (gone(m)) return USB_ENODEV;
    uint8_t *cbw = m->cmd.virt, *csw = (uint8_t *)m->cmd.virt + 64;
    memset(cbw, 0, 31);
    put32(cbw, CBW_SIG);
    uint32_t tag = ++m->tag;
    put32(cbw + 4, tag);
    put32(cbw + 8, len);
    cbw[12] = dir_in ? 0x80 : 0x00;
    cbw[13] = (uint8_t)m->lun;
    cbw[14] = (uint8_t)cdblen;
    memcpy(cbw + 15, cdb, (size_t)cdblen);
    int r = usb_xfer_sync(d, m->out_dci, cbw, m->cmd.phys, 31, 5000, &act);
    if (r) goto transport;
    if (len) {
        int dci = dir_in ? m->in_dci : m->out_dci;
        r = usb_xfer_sync(d, dci, m->buf.virt, m->buf.phys, len, timeout_ms, &act);
        if (moved) *moved = act;
        if (r == USB_ESTALL) {
            r = usb_clear_halt(d, dci);               /* BOT 6.7.2: then read the CSW */
            if (r && r != USB_ESTALL) goto transport;
        } else if (r) {
            goto transport;
        }
    }
    for (int attempt = 0; attempt < 2; attempt++) {
        memset(csw, 0, 13);
        r = usb_xfer_sync(d, m->in_dci, csw, m->cmd.phys + 64, 13, timeout_ms, &act);
        if (r == USB_ESTALL && attempt == 0) { usb_clear_halt(d, m->in_dci); continue; }
        break;
    }
    if (r) goto transport;
    if (act != 13 || get32(csw) != CSW_SIG || get32(csw + 4) != tag) {
        kprintf("%s: invalid CSW (length %u, signature %08x, tag %u, want %u)\n", d->path, act,
                get32(csw), get32(csw + 4), tag);
        reset_recovery(m);
        return USB_EPROTO;
    }
    if (csw[12] == 2) {                               /* phase error (BOT 6.7) */
        kprintf("%s: phase error on SCSI command %02x\n", d->path, cdb[0]);
        reset_recovery(m);
        return USB_EPROTO;
    }
    return csw[12] == 0 ? 0 : 1;
transport:
    if (r != USB_ENODEV && r != USB_ESHUTDOWN) {
        if (r != USB_ETIMEDOUT || !gone(m)) reset_recovery(m);
    }
    return r;
}

/* REQUEST SENSE: returns key << 16 | asc << 8 | ascq, or -1. */
static int request_sense(struct msc *m) {
    uint8_t cdb[6] = { 0x03, 0, 0, 0, 18, 0 };
    uint32_t moved = 0;
    if (bot_cmd(m, cdb, 6, 1, 18, &moved, CMD_TIMEOUT_MS) != 0 || moved < 14) return -1;
    const uint8_t *s = m->buf.virt;
    return (s[2] & 0xF) << 16 | s[12] << 8 | s[13];
}

/* A command with sense on failure: 0, sense (> 0), or USB_E*. */
static int scsi(struct msc *m, const uint8_t *cdb, int cdblen, int dir_in, uint32_t len,
                uint32_t *moved, uint64_t timeout_ms) {
    int r = bot_cmd(m, cdb, cdblen, dir_in, len, moved, timeout_ms);
    if (r != 1) return r;
    int s = request_sense(m);
    return s > 0 ? s : 0x0B0000;                      /* no sense: call it "aborted command" */
}

static int rw_chunk(struct msc *m, uint64_t lba, uint32_t n, int write) {
    uint8_t cdb[16];
    int len;
    uint32_t bytes = n * m->block_size;
    memset(cdb, 0, sizeof cdb);
    if (lba + n <= 0xFFFFFFFFull) {                   /* READ/WRITE(10), SBC-3 5.11/5.31 */
        cdb[0] = write ? 0x2A : 0x28;
        put_be32(cdb + 2, (uint32_t)lba);
        cdb[7] = (uint8_t)(n >> 8);
        cdb[8] = (uint8_t)n;
        len = 10;
    } else {                                          /* READ/WRITE(16) */
        cdb[0] = write ? 0x8A : 0x88;
        put_be32(cdb + 2, (uint32_t)(lba >> 32));
        put_be32(cdb + 6, (uint32_t)lba);
        put_be32(cdb + 10, n);
        len = 16;
    }
    int r = 0, timeouts = 0;
    for (int attempt = 0; attempt < 3; attempt++) {
        uint32_t moved = 0;
        r = scsi(m, cdb, len, !write, bytes, &moved, DATA_TIMEOUT_MS);
        if (r == 0 && moved == bytes) return 0;
        if (gone(m)) return BLK_EIO;
        if (r == USB_ETIMEDOUT && ++timeouts >= 2) break;   /* bounded: at most two 20 s waits */
        if (r == 0) r = USB_EIO;                      /* passed but short: retry */
        if (r > 0 && (r >> 16) == 6) continue;        /* UNIT ATTENTION: just retry */
        if (r > 0 && ((r >> 16) == 3 || (r >> 16) == 4 || (r >> 16) == 5 || (r >> 16) == 7)) break;
    }
    m->errors++;
    if (r > 0)
        kprintf("%s: %s error at LBA %lu (+%u): sense key %x, ASC/ASCQ %02x/%02x\n", m->bdev.name,
                write ? "write" : "read", (unsigned long)lba, n, r >> 16, (r >> 8) & 0xFF, r & 0xFF);
    else
        kprintf("%s: %s failed at LBA %lu (+%u): %s\n", m->bdev.name, write ? "write" : "read",
                (unsigned long)lba, n, usb_err_name(r));
    return r == USB_ETIMEDOUT ? BLK_ETIMEDOUT : BLK_EIO;
}

static int msc_rw(struct block_device *bd, uint64_t lba, uint32_t count, void *buf, int write) {
    struct msc *m = bd->ctx;
    if (gone(m)) return BLK_EIO;
    m->io_active++;
    uint32_t per = MSC_BUF / m->block_size;
    uint8_t *p = buf;
    int r = 0;
    while (count && !r) {
        uint32_t n = count < per ? count : per;
        if (write) memcpy(m->buf.virt, p, (size_t)n * m->block_size);
        r = rw_chunk(m, lba, n, write);
        if (!r && !write) memcpy(p, m->buf.virt, (size_t)n * m->block_size);
        lba += n;
        count -= n;
        p += (size_t)n * m->block_size;
        if (gone(m) && !r) r = BLK_EIO;
    }
    m->io_active--;
    return r;
}

static int msc_read(struct block_device *bd, uint64_t lba, uint32_t count, void *buf) {
    return msc_rw(bd, lba, count, buf, 0);
}
static int msc_write(struct block_device *bd, uint64_t lba, uint32_t count, const void *buf) {
    return msc_rw(bd, lba, count, (void *)buf, 1);
}

/* SYNCHRONIZE CACHE(10) (SBC-3 5.22). Many sticks have no cache and reject it: fine. */
static int msc_flush(struct block_device *bd) {
    struct msc *m = bd->ctx;
    if (gone(m)) return BLK_EIO;
    if (m->no_sync_cache) return 0;
    m->io_active++;
    uint8_t cdb[10] = { 0x35, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    int r = scsi(m, cdb, 10, 0, 0, NULL, 60000);
    m->io_active--;
    if (r > 0 && (r >> 16) == 5) { m->no_sync_cache = 1; return 0; }   /* ILLEGAL REQUEST */
    if (r == 0) return 0;
    kprintf("%s: SYNCHRONIZE CACHE failed (%x)\n", m->bdev.name, r);
    return BLK_EIO;
}

static const struct block_ops msc_ops = { msc_read, msc_write, msc_flush };

static void trim_copy(char *dst, const uint8_t *src, int n) {
    int k = 0;
    for (int i = 0; i < n; i++) dst[k++] = (src[i] >= 0x20 && src[i] < 0x7F) ? (char)src[i] : ' ';
    while (k && dst[k - 1] == ' ') k--;
    dst[k] = 0;
}

static int has_mounts(struct msc *m) {
    if (vfs_mount_of_device(&m->bdev)) return 1;
    for (int i = 0; i < block_device_count(); i++) {
        struct block_device *b = block_get(i);
        if (b && b->parent == &m->bdev && vfs_mount_of_device(b)) return 1;
    }
    return 0;
}

static int has_children(struct msc *m) {
    for (int i = 0; i < block_device_count(); i++) {
        struct block_device *b = block_get(i);
        if (b && b->parent == &m->bdev) return 1;
    }
    return 0;
}

/* Read the first sectors directly (not through the block layer: not registered yet). */
static uint32_t partition_signature(struct msc *m) {
    uint32_t crc = 0;
    uint64_t want = 34 * 512 / m->block_size + 2, lba = 0;      /* MBR + GPT header + entries */
    if (want > m->blocks) want = m->blocks;
    while (lba < want) {
        uint32_t n = (uint32_t)(want - lba), per = MSC_BUF / m->block_size;
        if (n > per) n = per;
        if (rw_chunk(m, lba, n, 0)) return 0;
        crc = crc32_ieee(crc, m->buf.virt, (size_t)n * m->block_size);
        lba += n;
    }
    return crc;
}

static int msc_probe(struct usb_interface *in) {
    struct usb_device *d = in->dev;
    int in_dci = 0, out_dci = 0;
    for (int i = 0; i < in->nep; i++) {
        if ((in->ep[i].attr & 3) != USB_EP_BULK) continue;
        if (in->ep[i].addr & 0x80) { if (!in_dci) in_dci = usb_ep_dci(in->ep[i].addr); }
        else if (!out_dci) out_dci = usb_ep_dci(in->ep[i].addr);
    }
    if (!in_dci || !out_dci) return -1;
    struct msc *m = kzalloc(sizeof *m);
    if (!m) return -1;
    strlcpy(m->bdev.name, "usb(new)", sizeof m->bdev.name);
    m->dev = d;
    m->intf = in;
    m->ifnum = in->num;
    m->in_dci = in_dci;
    m->out_dci = out_dci;
    if (usb_dma_alloc(d->hc, &m->cmd, 1) || usb_dma_alloc_aligned(d->hc, &m->buf, MSC_BUF / PAGE_SIZE, MSC_BUF / PAGE_SIZE)) {
        usb_dma_free(&m->cmd);
        kfree(m);
        return -1;
    }
    const char *why = "";
    uint8_t lun = 0;
    /* GET MAX LUN (BOT 3.2): devices with one LUN may STALL it. */
    if (usb_control(d, USB_RT_IN | USB_RT_CLASS | USB_RT_INTF, 0xFE, 0, (uint16_t)m->ifnum, &lun, 1, 2000) == 1 && lun < 16)
        m->maxlun = lun;
    uint8_t cdb[16];
    uint32_t moved = 0;
    int r = -1;
    for (int attempt = 0; attempt < 2 && r != 0; attempt++) {
        uint8_t inq[6] = { 0x12, 0, 0, 0, 36, 0 };   /* INQUIRY (SPC-4 6.6) */
        r = scsi(m, inq, 6, 1, 36, &moved, CMD_TIMEOUT_MS);
        if (r == USB_ETIMEDOUT || gone(m)) break;     /* not responding: do not wait again */
    }
    if (r != 0 || moved < 32) { why = r == USB_ETIMEDOUT ? "INQUIRY timed out" : "INQUIRY failed"; goto fail; }
    const uint8_t *q = m->buf.virt;
    int type = q[0] & 0x1F;
    trim_copy(m->vendor, q + 8, 8);
    trim_copy(m->product, q + 16, 16);
    if ((q[0] >> 5) != 0 || (type != 0x00 && type != 0x0E)) {
        kprintf("usb %s: mass storage \"%s %s\" is SCSI device type %#x, not a disk: not used\n", d->path,
                m->vendor, m->product, type);
        why = NULL;
        goto fail;
    }
    /* TEST UNIT READY until ready (SBC-3 4.13): power-on UNIT ATTENTION, spin-up NOT READY.
     * Bounded at 5 s; "medium not present" (card readers) gives up at once. */
    uint64_t end = usb_now_ms() + 5000;
    for (;;) {
        uint8_t tur[6] = { 0, 0, 0, 0, 0, 0 };
        r = scsi(m, tur, 6, 0, 0, NULL, CMD_TIMEOUT_MS);
        if (r == 0) break;
        if (r < 0 && gone(m)) { why = "unplugged"; goto fail; }
        if (r == USB_ETIMEDOUT) { why = "TEST UNIT READY timed out"; goto fail; }
        if (r > 0 && (r >> 16) == 2 && ((r >> 8) & 0xFF) == 0x3A) { why = "no medium"; goto fail; }
        if (usb_now_ms() > end) { why = "not ready after 5 s"; goto fail; }
        if (r > 0 && (r >> 16) == 6) continue;
        usb_sleep_ms(100);
    }
    /* READ CAPACITY(10), and (16) when the disk is too big for 32-bit LBAs (SBC-3 5.15/5.16). */
    memset(cdb, 0, sizeof cdb);
    cdb[0] = 0x25;
    for (int attempt = 0; attempt < 3; attempt++) {
        r = scsi(m, cdb, 10, 1, 8, &moved, CMD_TIMEOUT_MS);
        if (r == 0 && moved >= 8) break;
        if (gone(m) || r == USB_ETIMEDOUT) break;
    }
    if (r != 0 || moved < 8) { why = "READ CAPACITY failed"; goto fail; }
    uint64_t last = be32(m->buf.virt);
    m->block_size = be32((uint8_t *)m->buf.virt + 4);
    if (last == 0xFFFFFFFFu) {
        memset(cdb, 0, sizeof cdb);
        cdb[0] = 0x9E;
        cdb[1] = 0x10;
        cdb[13] = 32;
        r = scsi(m, cdb, 16, 1, 32, &moved, CMD_TIMEOUT_MS);
        if (r != 0 || moved < 12) { why = "READ CAPACITY(16) failed"; goto fail; }
        const uint8_t *c = m->buf.virt;
        last = (uint64_t)be32(c) << 32 | be32(c + 4);
        m->block_size = be32(c + 8);
    }
    m->blocks = last + 1;
    if (m->block_size < 512 || m->block_size > 4096 || (m->block_size & (m->block_size - 1)) || !last) {
        kprintf("usb %s: unusable capacity: %lu blocks of %u bytes\n", d->path, (unsigned long)m->blocks, m->block_size);
        why = NULL;
        goto fail;
    }
    /* Write protect: MODE SENSE(6), header byte 2 bit 7 (SBC-3 6.4.1). Best effort. */
    int wp = 0;
    uint8_t ms[6] = { 0x1A, 0, 0x3F, 0, 192, 0 };
    if (scsi(m, ms, 6, 1, 192, &moved, CMD_TIMEOUT_MS) == 0 && moved >= 4) wp = (((uint8_t *)m->buf.virt)[2] & 0x80) != 0;
    if (gone(m)) { why = "unplugged"; goto fail; }

    ksnprintf(m->ident, sizeof m->ident, "%04x:%04x %s %lu %u", usb_vid(d), usb_pid(d), d->serial,
              (unsigned long)m->blocks, m->block_size);
    m->ptsig = partition_signature(m);
    if (gone(m)) { why = "unplugged"; goto fail; }

    /* A dead entry to reuse? */
    struct msc *o = NULL;
    int same = 0;
    for (struct msc *c = all_msc; c; c = c->next) {
        if (!c->dead || c->dev || c->io_active || has_mounts(c)) continue;
        if (!strcmp(c->ident, m->ident) && c->ptsig == m->ptsig && m->ptsig) { o = c; same = 1; break; }
        if (!o && !has_children(c)) o = c;
    }
    if (o) {
        o->dev = m->dev;
        o->intf = in;
        o->ifnum = m->ifnum;
        o->in_dci = m->in_dci;
        o->out_dci = m->out_dci;
        o->maxlun = m->maxlun;
        o->lun = 0;
        o->buf = m->buf;
        o->cmd = m->cmd;
        o->tag = m->tag;
        o->no_sync_cache = 0;
        o->block_size = m->block_size;
        o->blocks = m->blocks;
        o->ptsig = m->ptsig;
        memcpy(o->vendor, m->vendor, sizeof o->vendor);
        memcpy(o->product, m->product, sizeof o->product);
        memcpy(o->ident, m->ident, sizeof o->ident);
        kfree(m);
        m = o;
    } else {
        m->index = msc_count++;
        ksnprintf(m->bdev.name, sizeof m->bdev.name, "usb%d", m->index);
        m->bdev.ops = &msc_ops;
        m->bdev.ctx = m;
    }
    m->bdev.sector_size = m->block_size;
    m->bdev.sector_count = m->blocks;
    m->bdev.read_only = wp;
    ksnprintf(m->bdev.model, sizeof m->bdev.model, "%s %s", m->vendor, m->product);
    in->drvdata = m;
    uint64_t mib = m->blocks * m->block_size >> 20;
    kprintf("usb %s: %s: \"%s %s\", %lu MiB (%lu x %u bytes)%s%s%s\n", d->path, m->bdev.name, m->vendor,
            m->product, (unsigned long)mib, (unsigned long)m->blocks, m->block_size, wp ? ", write-protected" : "",
            m->maxlun ? ", only LUN 0 used" : "", o ? (same ? ", same stick again" : ", name reused") : "");
    m->dead = 0;
    if (!m->registered) {
        if (block_register(&m->bdev)) {
            /* Registry full: keep the struct (it is in all_msc) but unusable. */
            kprintf("usb %s: %s could not be registered\n", d->path, m->bdev.name);
            m->dead = 1;
        } else {
            m->registered = 1;
        }
        m->next = all_msc;
        all_msc = m;
    }
    if (m->registered && !same) block_scan_partitions(&m->bdev);
    return 0;

fail:
    if (why && *why) kprintf("usb %s: mass storage not used: %s\n", d->path, why);
    usb_dma_free(&m->buf);
    usb_dma_free(&m->cmd);
    kfree(m);
    return -1;
}

static void msc_disconnect(struct usb_interface *in) {
    struct msc *m = in->drvdata;
    if (!m) return;
    m->dead = 1;
    /* No I/O can be in progress (it never sleeps; we run in usbd), but a preemptible
     * kernel thread could have been stopped in the middle of one: wait for it, bounded. */
    for (int i = 0; i < 500 && m->io_active; i++) usb_sleep_ms(10);
    m->dev = NULL;
    m->intf = NULL;
    if (m->io_active) {
        kprintf("%s: I/O still active after removal: its buffers are not freed\n", m->bdev.name);
        m->buf.phys = m->cmd.phys = 0;   /* leaked, never reused */
    }
    usb_dma_free(&m->buf);
    usb_dma_free(&m->cmd);
    if (m->registered) {
        kprintf("%s: removed%s\n", m->bdev.name, has_mounts(m) ? " while mounted: its filesystem now gets I/O errors" : "");
        ksnprintf(m->bdev.model, sizeof m->bdev.model, "(removed) %s %s", m->vendor, m->product);
    }
}

static const struct usb_device_id msc_ids[] = {
    { 0, 0, 0x08, 0x06, 0x50 },        /* SCSI transparent, Bulk-Only */
    { 0, 0, 0x08, 0x01, 0x50 },        /* RBC (some card readers), same commands */
    USB_ID_END,
};
const struct usb_driver usb_msc_driver = {
    .name = "usb-storage", .ids = msc_ids, .probe = msc_probe, .disconnect = msc_disconnect, .recover = NULL,
};
