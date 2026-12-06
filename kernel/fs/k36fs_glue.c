/* Glue between the block layer (block.h), the K36FS library (k36fs.h) and the VFS.
 *
 * - An adapter presents a struct block_device (512- or 4096-byte sectors, whole disk or
 *   partition) as a struct kfs_blockdev with 4096-byte blocks. flush is passed through: the
 *   journal uses it as its write barrier, so it must reach FLUSH CACHE on the disk.
 * - The ops table maps VFS calls onto the inode-based library calls.
 * - The realtime clock (CMOS RTC read once, then advanced by the monotonic timer) gives the
 *   library real timestamps through kfs_set_clock.
 * - vfs_mount_root picks the root volume at boot. */
#define K36_TRACE_KERNEL
#include "../../user/include/k36_trace.h"
#include <kernel/vfs.h>
#include <kernel/io.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/string.h>
#include <kernel/timer.h>
#include <kernel/block.h>
#include <k36fs.h>
#include <kernel/trace.h>
#include "kfs_internal.h"

/* ---- realtime clock ------------------------------------------------------------ */

static uint8_t cmos_read(uint8_t reg) { outb(0x70, reg); io_wait(); return inb(0x71); }

/* Days since 1970-01-01 of a proleptic Gregorian date (H. Hinnant's days_from_civil). */
static int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

/* Seconds since the epoch from the CMOS RTC (MC146818 registers 0x00-0x09, status B 0x0B
 * for BCD/12-hour format; 0x32 is the usual century register, unreliable, so assume 20xx).
 * Returns 0 if the clock reads garbage. Assumes the RTC holds UTC. */
static uint64_t rtc_epoch_seconds(void) {
    uint8_t t[6], prev[6];
    const uint8_t regs[6] = { 0x00, 0x02, 0x04, 0x07, 0x08, 0x09 };
    int tries = 0;
    memset(t, 0, sizeof t);
    do {
        memcpy(prev, t, sizeof t);
        /* Wait out an update in progress (status A bit 7), then read until two reads agree. */
        for (int w = 0; w < 100000 && (cmos_read(0x0A) & 0x80); w++) ;
        for (int i = 0; i < 6; i++) t[i] = cmos_read(regs[i]);
    } while ((tries++ == 0 || memcmp(prev, t, sizeof t)) && tries < 5);
    uint8_t status_b = cmos_read(0x0B);
    int pm = t[2] & 0x80;
    t[2] &= 0x7f;
    if (!(status_b & 0x04))
        for (int i = 0; i < 6; i++) t[i] = (uint8_t)((t[i] & 0x0f) + (t[i] >> 4) * 10);
    if (!(status_b & 0x02)) t[2] = (uint8_t)(t[2] % 12 + (pm ? 12 : 0));
    if (t[4] < 1 || t[4] > 12 || t[3] < 1 || t[3] > 31 || t[2] > 23 || t[1] > 59 || t[0] > 60)
        return 0;
    int64_t days = days_from_civil(2000 + t[5], t[4], t[3]);
    return (uint64_t)(days * 86400 + t[2] * 3600 + t[1] * 60 + t[0]);
}

static uint64_t clock_base_ns; /* realtime minus timer_ns() */
static int clock_ready;

void vfs_set_now_ns(uint64_t ns) {
    clock_base_ns = ns - timer_ns();
    clock_ready = 1;
}

uint64_t vfs_now_ns(void) {
    if (!clock_ready) {
        uint64_t s = rtc_epoch_seconds();
        clock_base_ns = s * 1000000000ull - timer_ns();
        clock_ready = 1;
    }
    return clock_base_ns + timer_ns();
}

/* ---- block device adapter -------------------------------------------------------- */

struct adapter {
    struct kfs_blockdev nbd;
    struct block_device *bd;
    uint32_t spb;       /* sectors per 4 KiB block */
};

/* Bound one block-layer request; drivers bounce through their own buffers. */
#define ADAPTER_CHUNK 64u

static int ad_read(void *ctx, uint64_t block, uint32_t count, void *buf) {
    struct adapter *a = ctx;
    uint8_t *p = buf;
    if (block + count > a->nbd.block_count || block + count < block) return KFS_EIO;
    while (count) {
        uint32_t n = count < ADAPTER_CHUNK ? count : ADAPTER_CHUNK;
        if (block_read(a->bd, block * a->spb, n * a->spb, p) < 0) {
            kprintf("vfs: %s: read error at block %lu\n", a->bd->name, block);
            return KFS_EIO;
        }
        block += n; count -= n; p += (size_t)n * KFS_BLOCK_SIZE;
    }
    return 0;
}

static int ad_write(void *ctx, uint64_t block, uint32_t count, const void *buf) {
    struct adapter *a = ctx;
    const uint8_t *p = buf;
    if (block + count > a->nbd.block_count || block + count < block) return KFS_EIO;
    while (count) {
        uint32_t n = count < ADAPTER_CHUNK ? count : ADAPTER_CHUNK;
        if (block_write(a->bd, block * a->spb, n * a->spb, p) < 0) {
            kprintf("vfs: %s: write error at block %lu\n", a->bd->name, block);
            return KFS_EIO;
        }
        block += n; count -= n; p += (size_t)n * KFS_BLOCK_SIZE;
    }
    return 0;
}

static int ad_flush(void *ctx) {
    struct adapter *a = ctx;
    return block_flush(a->bd) < 0 ? KFS_EIO : 0;
}

static int adapter_init(struct adapter *a, struct block_device *bd) {
    if (!bd->sector_size || bd->sector_size > KFS_BLOCK_SIZE || KFS_BLOCK_SIZE % bd->sector_size)
        return -VFS_EINVAL;
    a->bd = bd;
    a->spb = KFS_BLOCK_SIZE / bd->sector_size;
    a->nbd.ctx = a;
    a->nbd.block_count = bd->sector_count / a->spb;
    a->nbd.read = ad_read;
    a->nbd.write = ad_write;
    a->nbd.flush = ad_flush;
    return 0;
}

/* ---- tracing (docs/observe-iosync.md) -------------------------------------------------
 * The library tells us about journal and mount events through KFS_TRACE_* (kfs_internal.h);
 * we add the name of the device the volume is on. The adapter is the kfs_blockdev's ctx. */
_Static_assert(KFS_TJ_BEGIN == K36TR_J_BEGIN && KFS_TJ_BLOCK == K36TR_J_BLOCK &&
               KFS_TJ_REVOKE == K36TR_J_REVOKE && KFS_TJ_COMMIT_START == K36TR_J_COMMIT_START &&
               KFS_TJ_LOG_BODY == K36TR_J_LOG_BODY && KFS_TJ_COMMIT_RECORD == K36TR_J_COMMIT_RECORD &&
               KFS_TJ_COMMIT_DONE == K36TR_J_COMMIT_DONE && KFS_TJ_CKPT_BEGIN == K36TR_J_CKPT_BEGIN &&
               KFS_TJ_CKPT_HOME == K36TR_J_CKPT_HOME && KFS_TJ_CKPT_END == K36TR_J_CKPT_END,
               "KFS_TJ_* must match K36TR_J_*");
_Static_assert(KFS_TF_MOUNT == K36TR_FS_MOUNT && KFS_TF_UNMOUNT == K36TR_FS_UNMOUNT &&
               KFS_TF_SYNC == K36TR_FS_SYNC, "KFS_TF_* must match K36TR_FS_*");

static const char *dev_name(const struct kfs_blockdev *nbd) {
    const struct adapter *a = nbd ? nbd->ctx : 0;
    return a && a->bd ? a->bd->name : "";
}

void kfs_trace_journal(const struct kfs_blockdev *dev, int op, uint64_t seq, uint64_t a,
                       uint64_t b, uint64_t jfirst, uint32_t jlen, uint32_t nblocks,
                       uint32_t nrevokes) {
    trace_fs_journal(dev_name(dev), op, seq, a, b, jfirst, jlen, nblocks, nrevokes);
}

void kfs_trace_fs(const struct kfs_blockdev *dev, int op, uint64_t a, uint64_t b) {
    trace_fs_event(dev_name(dev), op, a, b);
}

/* Recovery at mount tells the tracer what it decides for every logged block, through the
 * hook the lab 7 tools use on the host (kfs_replay_trace): set only while a trace session
 * is running and only for the duration of kfs_mount. */
static const char *replay_dev;
static void replay_note(uint64_t seq, uint64_t target, uint64_t revoked_by, uint32_t pos) {
    (void)pos;
    trace_fs_journal(replay_dev, K36TR_J_REPLAY, seq, target, revoked_by, 0, 0, 0, 0);
}

/* ---- error mapping --------------------------------------------------------------- */

static int map_err(int e) {
    if (e >= 0) return e;
    if (e == KFS_ECORRUPT) {
        /* Checksum/structure failure: the user sees an I/O error; the log says why. */
        kprintf("vfs: K36FS reported on-disk corruption (run fsck.k36fs on the image)\n");
        return -VFS_EIO;
    }
    if (e == KFS_EBADFS) return -VFS_EINVAL;
    if (e < -4095) return -VFS_EIO;
    return e; /* the other KFS_E* values are Linux errno numbers already */
}
static int64_t map_err64(int64_t e) { return e < 0 ? map_err((int)e) : e; }

/* ---- ops ------------------------------------------------------------------------- */

#define FS(m) ((struct kfs_fs *)(m)->fs)

static int g_lookup(struct vfs_mount *m, vfs_ino_t dir, const char *name, vfs_ino_t *out) {
    kfs_ino_t i = 0;
    int r = map_err(kfs_lookup(FS(m), dir, name, &i));
    if (r >= 0) *out = i;
    return r;
}
static int g_getattr(struct vfs_mount *m, vfs_ino_t ino, struct vfs_stat *st) {
    struct kfs_stat s;
    int r = map_err(kfs_stat(FS(m), ino, &s));
    if (r < 0) return r;
    memset(st, 0, sizeof *st);
    st->ino = s.ino; st->mode = s.mode; st->nlink = s.nlink; st->uid = s.uid; st->gid = s.gid;
    st->size = s.size; st->blocks = s.blocks; st->blksize = KFS_BLOCK_SIZE;
    st->atime_ns = s.atime_ns; st->mtime_ns = s.mtime_ns; st->ctime_ns = s.ctime_ns;
    st->crtime_ns = s.crtime_ns;
    return 0;
}
static int g_create(struct vfs_mount *m, vfs_ino_t dir, const char *name, uint32_t perm, vfs_ino_t *out) {
    kfs_ino_t i = 0;
    int r = map_err(kfs_create(FS(m), dir, name, perm, &i));
    if (r >= 0 && out) *out = i;
    return r;
}
static int g_mkdir(struct vfs_mount *m, vfs_ino_t dir, const char *name, uint32_t perm, vfs_ino_t *out) {
    kfs_ino_t i = 0;
    int r = map_err(kfs_mkdir(FS(m), dir, name, perm, &i));
    if (r >= 0 && out) *out = i;
    return r;
}
static int g_symlink(struct vfs_mount *m, vfs_ino_t dir, const char *name, const char *target) {
    kfs_ino_t i;
    return map_err(kfs_symlink(FS(m), dir, name, target, &i));
}
static int g_readlink(struct vfs_mount *m, vfs_ino_t ino, char *buf, size_t cap) {
    return map_err(kfs_readlink(FS(m), ino, buf, cap));
}
static int g_link(struct vfs_mount *m, vfs_ino_t dir, const char *name, vfs_ino_t target) {
    return map_err(kfs_link(FS(m), dir, name, target));
}
static int g_unlink(struct vfs_mount *m, vfs_ino_t dir, const char *name) {
    return map_err(kfs_unlink(FS(m), dir, name));
}
static int g_rmdir(struct vfs_mount *m, vfs_ino_t dir, const char *name) {
    return map_err(kfs_rmdir(FS(m), dir, name));
}
static int g_rename(struct vfs_mount *m, vfs_ino_t od, const char *on, vfs_ino_t nd, const char *nn) {
    return map_err(kfs_rename(FS(m), od, on, nd, nn));
}
static int64_t g_read(struct vfs_mount *m, vfs_ino_t ino, uint64_t off, void *buf, size_t len) {
    return map_err64(kfs_read(FS(m), ino, off, buf, len));
}
static int64_t g_write(struct vfs_mount *m, vfs_ino_t ino, uint64_t off, const void *buf, size_t len) {
    return map_err64(kfs_write(FS(m), ino, off, buf, len));
}
static int g_truncate(struct vfs_mount *m, vfs_ino_t ino, uint64_t size) {
    return map_err(kfs_truncate(FS(m), ino, size));
}
static int g_readdir(struct vfs_mount *m, vfs_ino_t dir, uint64_t *cookie, struct vfs_dirent *out) {
    static struct kfs_dirent d; /* 270 bytes: keep it off the (small, recursive) stack */
    int r = map_err(kfs_readdir(FS(m), dir, cookie, &d));
    if (r <= 0) return r;
    out->ino = d.ino;
    out->type = d.mode & VFS_S_IFMT;
    size_t n = d.name_len <= VFS_NAME_MAX ? d.name_len : VFS_NAME_MAX;
    memcpy(out->name, d.name, n);
    out->name[n] = 0;
    return 1;
}
static int g_sync(struct vfs_mount *m) {
    if (__builtin_expect(trace_on, 0)) trace_fs_event(m->dev ? m->dev->name : "", K36TR_FS_SYNC, 0, 0);
    return map_err(kfs_sync(FS(m)));
}
static int g_statfs(struct vfs_mount *m, struct vfs_statfs *out) {
    struct kfs_statfs s;
    int r = map_err(kfs_statfs(FS(m), &s));
    if (r < 0) return r;
    memset(out, 0, sizeof *out);
    strlcpy(out->fstype, "k36fs", sizeof out->fstype);
    strlcpy(out->device, m->dev ? m->dev->name : "?", sizeof out->device);
    memcpy(out->label, s.label, sizeof out->label);
    out->label[sizeof out->label - 1] = 0;
    out->block_size = KFS_BLOCK_SIZE;
    out->total_blocks = s.total_blocks; out->free_blocks = s.free_blocks;
    out->total_inodes = s.total_inodes; out->free_inodes = s.free_inodes;
    out->journal_blocks = s.journal_blocks;
    out->journal_replayed = s.journal_replayed_txns;
    out->read_only = m->read_only;
    return 0;
}
static int g_unmount(struct vfs_mount *m) {
    int r = map_err(kfs_unmount(FS(m)));
    /* kfs_unmount frees the fs even on a final write error; the adapter is ours to free. */
    kfree(m->priv);
    m->priv = 0;
    m->fs = 0;
    return r;
}

/* Open files and working directories pin their inode: unlinking the last name then parks
 * it on the library's orphan list instead of freeing it (POSIX unlink-while-open). */
static int g_hold(struct vfs_mount *m, vfs_ino_t ino) { return map_err(kfs_inode_hold(FS(m), ino)); }
static int g_release(struct vfs_mount *m, vfs_ino_t ino) { return map_err(kfs_inode_release(FS(m), ino)); }
static int g_chmod(struct vfs_mount *m, vfs_ino_t ino, uint32_t perm) {
    return map_err(kfs_chmod(FS(m), ino, perm));
}

static void g_set_creds(struct vfs_mount *m, uint32_t uid, uint32_t gid) { kfs_set_creds(FS(m), uid, gid); }
static int g_chown(struct vfs_mount *m, vfs_ino_t ino, uint32_t uid, uint32_t gid) {
    return map_err(kfs_chown(FS(m), ino, uid, gid));
}
static int g_utimens(struct vfs_mount *m, vfs_ino_t ino, uint64_t a, uint64_t t) {
    return map_err(kfs_utimens(FS(m), ino, a, t));
}

static const struct vfs_fs_ops k36fs_ops = {
    .name = "k36fs",
    .lookup = g_lookup, .getattr = g_getattr, .create = g_create, .mkdir = g_mkdir,
    .symlink = g_symlink, .readlink = g_readlink, .link = g_link, .unlink = g_unlink,
    .rmdir = g_rmdir, .rename = g_rename, .read = g_read, .write = g_write,
    .truncate = g_truncate, .readdir = g_readdir, .sync = g_sync, .statfs = g_statfs,
    .unmount = g_unmount, .hold = g_hold, .release = g_release, .chmod = g_chmod,
    .set_creds = g_set_creds, .chown = g_chown, .utimens = g_utimens,
};

/* ---- filesystem type ------------------------------------------------------------- */

static int t_probe(struct block_device *dev) {
    struct adapter a;
    int r = adapter_init(&a, dev);
    if (r < 0) return r;
    if (a.nbd.block_count < 2) return -VFS_EINVAL;
    return kfs_probe(&a.nbd) == 0 ? 0 : -VFS_EINVAL;
}

/* The home volume (label "k36-home", made by `make run` as home.img and mounted on /home by
 * /sbin/mounthome) holds the users' own files. It is a K36FS volume like the root, so the
 * root selection below must be able to tell them apart: it skips this label. */
#define K36FS_HOME_LABEL "k36-home"
static int is_home_volume(struct block_device *dev) {
    struct adapter a;
    char label[33];
    if (adapter_init(&a, dev) < 0 || a.nbd.block_count < 2) return 0;
    return kfs_probe_label(&a.nbd, label) == 0 && !strcmp(label, K36FS_HOME_LABEL);
}

static int t_mount(struct block_device *dev, unsigned flags, struct vfs_mount *m) {
    struct adapter *a = kzalloc(sizeof *a);
    if (!a) return -VFS_ENOMEM;
    int r = adapter_init(a, dev);
    if (r < 0) { kfree(a); return r; }
    unsigned nflags = (flags & VFS_MOUNT_RDONLY) || dev->read_only ? KFS_MOUNT_RDONLY : 0;
    /* Initialise the realtime clock now so replayed/updated timestamps are real. */
    vfs_now_ns();
    struct kfs_fs *fs = 0;
    int tracing = trace_on && !kfs_replay_trace;
    if (tracing) { replay_dev = dev->name; kfs_replay_trace = replay_note; }
    r = kfs_mount(&a->nbd, nflags, &fs);
    if (tracing) kfs_replay_trace = 0;
    if (r < 0 || !fs) {
        kfree(a);
        if (r == KFS_EBADFS) kprintf("vfs: %s: not a K36FS volume (or unsupported version)\n", dev->name);
        return r < 0 ? map_err(r) : -VFS_EIO;
    }
    kfs_set_clock(fs, vfs_now_ns);
    m->ops = &k36fs_ops;
    m->fs = fs;
    m->priv = a;
    m->dev = dev;
    m->root = KFS_ROOT_INO;
    m->read_only = nflags != 0;
    return 0;
}

static const struct vfs_fstype k36fs_type = { "k36fs", t_probe, t_mount };
const struct vfs_fstype *vfs_k36fs_type(void) { return &k36fs_type; }

int vfs_mkfs(struct block_device *dev, const char *label) {
    if (dev->read_only) return -VFS_EROFS;
    struct adapter a;
    int r = adapter_init(&a, dev);
    if (r < 0) return r;
    struct kfs_format_opts o;
    memset(&o, 0, sizeof o);
    o.label = label;
    o.now_ns = vfs_now_ns();
    return map_err(kfs_format(&a.nbd, &o));
}

/* ---- classification (lsblk, mkfs safety checks, root selection) ------------------ */

static const uint8_t guid_k36fs[16] = K36FS_GPT_TYPE_GUID;
/* EFI System Partition C12A7328-F81F-11D2-BA4B-00A0C93EC93B, on-disk byte order. */
static const uint8_t guid_esp[16] = { 0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11,
                                      0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B };
static const uint8_t guid_zero[16];

const char *vfs_probe_type(struct block_device *dev) {
    if (t_probe(dev) == 0) return "k36fs";
    uint32_t ss = dev->sector_size;
    if (!ss || ss > 4096 || !dev->sector_count) return "";
    uint8_t *buf = kmalloc(ss * 2);
    if (!buf) return "";
    const char *type = "";
    uint32_t n = dev->sector_count >= 2 ? 2 : 1;
    if (block_read(dev, 0, n, buf) == 0) {
        int sig = buf[510] == 0x55 && buf[511] == 0xAA;
        if (n == 2 && !memcmp(buf + ss, "EFI PART", 8)) type = "gpt";
        else if (sig && (!memcmp(buf + 82, "FAT32", 5) || !memcmp(buf + 54, "FAT1", 4)))
            type = "fat";
        else if (sig && !dev->parent) type = "mbr";
    }
    kfree(buf);
    if (!*type && dev->parent) {
        if (!memcmp(dev->part_type_guid, guid_esp, 16)) type = "efi-system";
        else if (!memcmp(dev->part_type_guid, guid_k36fs, 16)) type = "k36fs?";
    }
    if (!strcmp(type, "fat") && dev->parent && !memcmp(dev->part_type_guid, guid_esp, 16))
        type = "efi-system";
    return type;
}

/* ---- root mount ------------------------------------------------------------------ */

static int is_boot_like(struct block_device *d) {
    const char *t = vfs_probe_type(d);
    return !strcmp(t, "fat") || !strcmp(t, "efi-system");
}

int vfs_mount_root(void) {
    int n = block_device_count();
    struct block_device *pick = 0;
    const char *why = "";
    /* Pass 1: a GPT partition typed as K36FS (the installed-system layout). */
    for (int i = 0; i < n && !pick; i++) {
        struct block_device *d = block_get(i);
        if (!d || !d->parent || !memcmp(d->part_type_guid, guid_zero, 16)) continue;
        if (memcmp(d->part_type_guid, guid_k36fs, 16)) continue;
        if (is_home_volume(d)) continue;
        if (t_probe(d) == 0) { pick = d; why = "K36FS GPT partition"; }
        else kprintf("vfs: %s has the K36FS partition type but no valid superblock\n", d->name);
    }
    /* Pass 2: any device holding a K36FS superblock (QEMU's raw second disk). The FAT boot
     * disk simply fails the probe; it is skipped without noise. */
    for (int i = 0; i < n && !pick; i++) {
        struct block_device *d = block_get(i);
        if (!d || is_home_volume(d)) continue;
        if (t_probe(d) == 0) { pick = d; why = d->parent ? "partition with a K36FS superblock"
                                                          : "disk with a K36FS superblock"; }
    }
    if (!pick) {
        int boot = 0;
        for (int i = 0; i < n; i++) { struct block_device *d = block_get(i); if (d && is_boot_like(d)) boot++; }
        kprintf("vfs: no K36FS volume found on %d block device(s)%s; running without a root "
                "filesystem (see 'lsblk' and 'help mkfs')\n", n, boot ? " (FAT boot disk skipped)" : "");
        return -VFS_ENOENT;
    }
    kprintf("vfs: root: %s (%s)\n", pick->name, why);
    int r = vfs_mount(pick->name, "/", 0);
    if (r < 0) {
        kprintf("vfs: mounting %s failed: %s\n", pick->name, vfs_strerror(r));
        return r;
    }
    return 0;
}
