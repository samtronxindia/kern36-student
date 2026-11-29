/* Destructive storage self-test, compiled only with STORAGE_SELFTEST (kernel/include/kernel/
 * storage.h). Runs on a fresh 4 MiB ramdisk and on STORAGE_SELFTEST_DEV (a scratch disk or
 * partition chosen by the tester) if it exists. Data pattern, so the host can check the image
 * file afterwards: little-endian 32-bit word k of the device (byte offset 4k, relative to the
 * tested device) = k * 2654435761 ^ seed, seeds below per region. */
#include <kernel/storage.h>

#ifdef STORAGE_SELFTEST
#include <kernel/block.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/string.h>
#include <kernel/timer.h>

/* Number of physically contiguous runs behind a virtual buffer (1 = contiguous). */
static unsigned phys_runs(const void *buf, size_t len) {
    uint64_t va = (uint64_t)buf & ~(PAGE_SIZE - 1), end = (uint64_t)buf + len, prev = 0;
    unsigned runs = 0;
    for (; va < end; va += PAGE_SIZE) {
        uint64_t pa = dma_virt_to_phys((const void *)va);
        if (!runs || pa != prev + PAGE_SIZE) runs++;
        prev = pa;
    }
    return runs;
}

static void fill(uint8_t *buf, uint64_t dev_off, size_t len, uint32_t seed) {
    for (size_t i = 0; i < len; i += 4) {
        uint32_t w = (uint32_t)((dev_off + i) / 4) * 2654435761u ^ seed;
        memcpy(buf + i, &w, 4);
    }
}

static int check(const uint8_t *buf, uint64_t dev_off, size_t len, uint32_t seed) {
    for (size_t i = 0; i < len; i += 4) {
        uint32_t w = (uint32_t)((dev_off + i) / 4) * 2654435761u ^ seed, got;
        memcpy(&got, buf + i, 4);
        if (got != w) {
            kprintf("selftest:   mismatch at device byte %lu: got %08x want %08x\n",
                    (unsigned long)(dev_off + i), got, w);
            return -1;
        }
    }
    return 0;
}

/* Write `count` sectors at lba from buf+misalign, read back into another buffer with a
 * different misalignment, compare. */
static int region(struct block_device *d, const char *what, uint64_t lba, uint32_t count,
                  size_t wmis, size_t rmis, uint32_t seed) {
    size_t len = (size_t)count * d->sector_size;
    uint8_t *wb = kmalloc(len + 64), *rb = kmalloc(len + 64);
    int r = -1;
    if (!wb || !rb) { kprintf("selftest: %s: out of memory\n", what); goto out; }
    fill(wb + wmis, lba * d->sector_size, len, seed);
    memset(rb, 0xA5, len + 64);
    uint64_t t0 = timer_ns();
    int w = block_write(d, lba, count, wb + wmis);
    uint64_t t1 = timer_ns();
    int rd = block_read(d, lba, count, rb + rmis);
    uint64_t t2 = timer_ns();
    if (w || rd) {
        kprintf("selftest: %s: FAIL (write %d, read %d)\n", what, w, rd);
        goto out;
    }
    if (check(rb + rmis, lba * d->sector_size, len, seed)) {
        kprintf("selftest: %s: FAIL (data mismatch)\n", what);
        goto out;
    }
    kprintf("selftest: %s: ok (lba %lu, %u sectors, buf +%lu/+%lu, %u/%u phys runs, write %lu us, "
            "read %lu us)\n", what, (unsigned long)lba, count, (unsigned long)wmis,
            (unsigned long)rmis, phys_runs(wb + wmis, len), phys_runs(rb + rmis, len),
            (unsigned long)((t1 - t0) / 1000), (unsigned long)((t2 - t1) / 1000));
    r = 0;
out:
    kfree(wb);
    kfree(rb);
    return r;
}

static int expect(const char *what, int got, int want) {
    if (got == want) return 0;
    kprintf("selftest: %s: FAIL (returned %d, expected %d)\n", what, got, want);
    return -1;
}

/* Safety interlock: device names follow PCI enumeration order, so "ahci1" is not always the
 * scratch disk. Only write if sector 0 is all zeros (fresh image) or holds our own pattern. */
static int looks_scratch(struct block_device *d) {
    uint8_t *b = kmalloc(d->sector_size);
    if (!b) return 0;
    int ok = block_read(d, 0, 1, b) == 0;
    if (ok) {
        int zero = 1;
        for (uint32_t i = 0; i < d->sector_size; i++) if (b[i]) { zero = 0; break; }
        uint32_t w;
        memcpy(&w, b, 4);
        ok = zero || w == 0x11111111u;
    }
    kfree(b);
    return ok;
}

static void run(struct block_device *d) {
    uint32_t ss = d->sector_size;
    uint64_t n = d->sector_count;
    kprintf("selftest: === %s: %lu sectors of %u bytes ===\n", d->name, (unsigned long)n, ss);
    if (!looks_scratch(d)) {
        kprintf("selftest: %s: sector 0 is neither zero nor a self-test pattern: NOT a scratch "
                "disk, refusing to write\n", d->name);
        return;
    }
    uint32_t multi = 3 * 4096 / ss + 1;           /* crosses >= 3 page boundaries */
    uint32_t big = (1u << 20) / ss + 3;           /* > 1 MiB: several commands */
    if (n / 2 < big + 256) { kprintf("selftest: %s too small\n", d->name); return; }
    int fails = 0;
    fails += region(d, "first sector", 0, 1, 0, 0, 0x11111111) != 0;
    fails += region(d, "middle sector", n / 2, 1, 0, 0, 0x22222222) != 0;
    fails += region(d, "last sector", n - 1, 1, 0, 0, 0x33333333) != 0;
    fails += region(d, "multi-sector, buffer +2", 64, multi, 2, 6, 0x44444444) != 0;
    fails += region(d, "multi-sector, buffer +1 (bounce)", 64 + 2 * multi, multi, 1, 3, 0x55555555) != 0;
    fails += region(d, "> 1 MiB, buffer +4", n / 2 + 8, big, 4, 8, 0x66666666) != 0;
    fails += expect("flush", block_flush(d), 0) != 0;

    uint8_t *b = kmalloc(2 * ss);
    if (b) {
        fails += expect("read at lba == count", block_read(d, n, 1, b), BLK_ERANGE);
        fails += expect("read straddling the end", block_read(d, n - 1, 2, b), BLK_ERANGE);
        fails += expect("read at lba 2^64-1", block_read(d, ~0ULL, 1, b), BLK_ERANGE);
        fails += expect("write straddling the end", block_write(d, n - 1, 2, b), BLK_ERANGE);
        fails += expect("read with count 0x80000000", block_read(d, 0, 0x80000000u, b), BLK_ERANGE);
        fails += expect("zero-length read", block_read(d, n, 0, b), 0);
        fails += expect("NULL buffer", block_read(d, 0, 1, NULL), BLK_EINVAL);
        /* Driver error path: bypass the block layer's bounds check with a copy of the whole
         * disk that claims to be bigger, read past the real end (the device must fail the
         * command: AHCI TFES / NVMe "LBA out of range"), then check the port still works. */
        struct block_device *root = d;
        while (root->parent) root = root->parent;
        struct block_device fake = *root;
        fake.sector_count = root->sector_count + 1000;
        int e = fake.ops->read(&fake, root->sector_count + 10, 1, b);
        int after = block_read(root, 0, 1, b);
        if (e >= 0 || after) {
            kprintf("selftest: device error path: FAIL (error read %d, read after %d)\n", e, after);
            fails++;
        } else {
            kprintf("selftest: device error path: ok (read past the end -> %d, next read ok)\n", e);
        }
        int ro = d->read_only;
        d->read_only = 1;
        fails += expect("write to read-only", block_write(d, 0, 1, b), BLK_EROFS);
        d->read_only = ro;
        kfree(b);
    }
    kprintf("selftest: %s: %s (%d failure(s))\n", d->name, fails ? "FAILED" : "PASSED", fails);
}

void storage_selftest(void) {
    kprintf("selftest: storage self-test (destructive on ram disk and %s)\n", STORAGE_SELFTEST_DEV);
    static const uint8_t k36_guid[16] = K36FS_GPT_TYPE_GUID;
    for (int i = 0; i < block_device_count(); i++) {
        struct block_device *b = block_get(i);
        if (b->parent && memcmp(b->part_type_guid, k36_guid, 16) == 0)
            kprintf("selftest: K36FS partition by type GUID: %s (start %lu, %lu sectors)\n",
                    b->name, (unsigned long)b->start_lba, (unsigned long)b->sector_count);
    }
    struct block_device *rd = ramdisk_create(4u << 20);
    if (rd) run(rd);
    struct block_device *d = block_find(STORAGE_SELFTEST_DEV);
    if (d) run(d);
    else kprintf("selftest: scratch device %s not present, skipped\n", STORAGE_SELFTEST_DEV);
}
#endif
