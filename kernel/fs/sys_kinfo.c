/* k36_kinfo(what, buf, cap): kernel information as text (formats in <kernel/kinfo.h>).
 * The text is built in a kernel buffer, then the first cap bytes are copied out; the return
 * value is the full length, so a caller can retry with a bigger buffer. */
#include "syscall_io.h"
#include <bootinfo.h>
#include <kernel/acpi.h>
#include <kernel/block.h>
#include <kernel/kinfo.h>
#include <kernel/mm.h>
#include <kernel/pci.h>
#include <kernel/printk.h>
#include <kernel/proc.h>
#include <kernel/string.h>
#include <kernel/tty.h>
#include <kernel/usb.h>
#include <kernel/vm.h>
#include <stdarg.h>

struct text { char *buf; size_t len, cap; int oom; };

static void tprintf(struct text *t, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void tprintf(struct text *t, const char *fmt, ...) {
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    int n = kvsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (n < 0 || t->oom) return;
    if ((size_t)n >= sizeof line) n = sizeof line - 1;
    if (t->len + (size_t)n + 1 > t->cap) {
        size_t nc = t->cap ? t->cap * 2 : 4096;
        while (nc < t->len + (size_t)n + 1) nc *= 2;
        char *nb = kmalloc(nc);
        if (!nb) { t->oom = 1; return; }
        if (t->buf) { memcpy(nb, t->buf, t->len); kfree(t->buf); }
        t->buf = nb;
        t->cap = nc;
    }
    memcpy(t->buf + t->len, line, (size_t)n);
    t->len += (size_t)n;
    t->buf[t->len] = 0;
}

static const char *dash(const char *s) { return s && *s ? s : "-"; }

static void k_blockdevs(struct text *t) {
    tprintf(t, "# NAME MAJ:MIN SIZE SECTOR RO PARENT CONTENT MOUNTPOINT MODEL\n");
    for (int i = 0; i < block_device_count(); i++) {
        struct block_device *d = block_get(i);
        if (!d) continue;
        const struct vfs_mount *m = 0;
        for (int k = 0; (m = vfs_get_mount(k)); k++) if (m->dev == d) break;
        tprintf(t, "%s 8:%d %lu %u %d %s %s %s %s\n", d->name, i,
                d->sector_count * d->sector_size, d->sector_size, d->read_only,
                d->parent ? d->parent->name : "-", dash(vfs_probe_type(d)),
                m ? m->path : "-", dash(d->model));
    }
}

static void k_mounts(struct text *t) {
    tprintf(t, "# DEVICE MOUNTPOINT FSTYPE RO BLOCK_SIZE BLOCKS FREE_BLOCKS INODES FREE_INODES LABEL\n");
    const struct vfs_mount *m;
    for (int k = 0; (m = vfs_get_mount(k)); k++) {
        struct vfs_statfs s;
        memset(&s, 0, sizeof s);
        if (m->ops->statfs) m->ops->statfs((struct vfs_mount *)m, &s);
        tprintf(t, "%s %s %s %d %u %lu %lu %lu %lu %s\n", m->dev ? m->dev->name : m->fstype,
                m->path, dash(m->fstype), m->read_only, s.block_size, s.total_blocks,
                s.free_blocks, s.total_inodes, s.free_inodes, dash(s.label));
    }
}

static void k_pci(struct text *t) {
    tprintf(t, "# SLOT VENDOR:DEVICE CLASS.SUB.PROGIF IRQ DESCRIPTION\n");
    for (int i = 0; i < pci_device_count(); i++) {
        const struct pci_device *d = pci_get_device(i);
        const char *v = pci_vendor_name(d->vendor_id);
        tprintf(t, "%02x:%02x.%x %04x:%04x %02x.%02x.%02x %u %s%s%s%s\n", d->bus, d->dev, d->func,
                d->vendor_id, d->device_id, d->class_code, d->subclass, d->prog_if, d->irq_line,
                pci_class_name(d), v ? " [" : "", v ? v : "", v ? "]" : "");
    }
}

static void k_meminfo(struct text *t) {
    uint64_t total = pmm_total_bytes(), free = pmm_free_bytes();
    tprintf(t, "MemTotal: %lu kB\nMemFree: %lu kB\nMemUsed: %lu kB\n", total >> 10, free >> 10,
            (total - free) >> 10);
}

static const struct boot_info *boot;
void io_set_boot_info(const struct boot_info *bi) { boot = bi; }

static int k_memmap(struct text *t) {
    static const char *names[] = { "?", "usable", "reserved", "acpi-reclaim", "acpi-nvs", "bad",
                                   "bootloader", "kernel", "framebuffer", "efi-runtime", "mmio" };
    if (!boot) return -VFS_ENODATA;
    tprintf(t, "# START END SIZE_KIB TYPE\n");
    for (uint64_t i = 0; i < boot->mmap_count; i++) {
        const struct boot_mmap_entry *e = &boot->mmap[i];
        tprintf(t, "%016lx %016lx %lu %s\n", e->base, e->base + e->length - 1, e->length >> 10,
                e->type < sizeof names / sizeof names[0] ? names[e->type] : "?");
    }
    return 0;
}

static void k_iostat(struct text *t) {
    struct tty_stats ts;
    tty_get_stats(&ts);
    int mounts = 0;
    while (vfs_get_mount(mounts)) mounts++;
    tprintf(t, "open_files %d\nmounts %d\ntty_rx_bytes %lu\ntty_signals %lu\ntty_opens %d\n"
            "tty_attached %d\nmem_free_kb %lu\n", file_count(), mounts, ts.rx_bytes, ts.signals,
            ts.opens, ts.attached, pmm_free_bytes() >> 10);
}

long sys_k36_kinfo(long what, long ubuf, long cap, long a3, long a4, long a5) {
    (void)a4; (void)a5;
    struct text t = { 0, 0, 0, 0 };
    long r = 0;
    switch (what) {
    case K36_KINFO_BLOCKDEVS: k_blockdevs(&t); break;
    case K36_KINFO_MOUNTS: k_mounts(&t); break;
    case K36_KINFO_PCI: k_pci(&t); break;
    case K36_KINFO_MEMINFO: k_meminfo(&t); break;
    case K36_KINFO_MEMMAP: r = k_memmap(&t); break;
    case K36_KINFO_IOSTAT: k_iostat(&t); break;
    case K36_KINFO_ACPI_POWER: case K36_KINFO_ACPI_THERMAL: case K36_KINFO_ACPI_DEVICES:
    case K36_KINFO_ACPI_PCIIRQ: case K36_KINFO_ACPI_IRQS: case K36_KINFO_ACPI_STATUS:
        t.buf = acpi_kinfo((int)what, &t.len, &r);    /* kernel/acpi/kinfo.c */
        break;
    case K36_KINFO_USB: case K36_KINFO_USB_DESC:
        t.buf = usb_kinfo_text((int)what, &t.len);     /* kernel/drivers/usb/core.c */
        if (!t.buf) r = -VFS_ENODATA;
        break;
    case K36_KINFO_CPUSTAT: case K36_KINFO_PROCSTAT: case K36_KINFO_THREADS:
        t.buf = proc_kinfo_text((int)what, &t.len);    /* kernel/proc/acct.c */
        if (!t.buf) r = -VFS_ENOMEM;
        break;
    case K36_KINFO_VMSTAT:
        t.buf = vm_kinfo_text(&t.len);                 /* kernel/mm/vmstat.c */
        if (!t.buf) r = -VFS_ENOMEM;
        break;
    case K36_KINFO_VMAS:
        t.buf = vm_kinfo_vmas((int)a3, &t.len, &r);    /* kernel/mm/vmstat.c; a3 = PID */
        break;
    case K36_KINFO_KLOG:
        t.buf = klog_snapshot(&t.len);                 /* kernel/lib/printk.c */
        if (!t.buf) r = -VFS_ENOMEM;
        break;
    default: return -VFS_EINVAL;
    }
    if (r == 0 && t.oom) r = -VFS_ENOMEM;
    if (r == 0 && cap > 0) {
        size_t n = t.len + 1 <= (unsigned long)cap ? t.len + 1 : (size_t)cap;
        if (copy_to_user((void *)ubuf, t.buf ? t.buf : "", t.buf ? n : 1) < 0) r = -VFS_EFAULT;
    }
    if (r == 0) r = (long)t.len;
    kfree(t.buf);
    return r;
}
