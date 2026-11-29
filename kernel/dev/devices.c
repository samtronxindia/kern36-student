/* Device files: what open() of a character or block device node turns into.
 *
 * A device node is just a name with a type (S_IFCHR / S_IFBLK) and a device number
 * (major, minor); devfs (devfs.c) presents them under /dev. Opening one calls dev_open(),
 * which picks the driver's file operations here by major number, Linux style:
 *   1:3 null  1:5 zero  1:7 full  1:8 random  1:9 urandom  1:11 kmsg   (major 1, "mem")
 *   4:1..4:4 tty1..tty4 (the virtual consoles)                          (major 4)
 *   5:0 tty (the caller's controlling terminal)   5:1 console (= tty1)  (major 5)
 *   8:N block device number N of the block layer (ahci0, ahci0p2, nvme0n1, ram0 ...)
 * Every byte moved here goes through the io_buf helpers, so user buffers are copied with
 * copy_to_user/copy_from_user, and large requests are done in bounded chunks. */
#include <kernel/block.h>
#include <kernel/dev.h>
#include <kernel/file.h>
#include <kernel/io.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/string.h>
#include <kernel/tty.h>
#include <kernel/uaccess.h>
#include <kernel/uapi_io.h>

#define CHUNK 4096u
#define MAX_PER_CALL (1u << 20)   /* /dev/zero and /dev/random return at most 1 MiB per read */

/* ---- /dev/null, /dev/zero, /dev/full ------------------------------------------------- */

static int64_t null_read(struct file *f, struct io_buf *b, uint64_t *off) {
    (void)f; (void)b; (void)off;
    return 0;                                    /* always end of file */
}
static int64_t sink_write(struct file *f, struct io_buf *b, uint64_t *off) {
    (void)f; (void)off;
    size_t n = iobuf_left(b);                    /* swallow everything */
    b->done += n;
    return (int64_t)n;
}
static int64_t full_write(struct file *f, struct io_buf *b, uint64_t *off) {
    (void)f; (void)b; (void)off;
    return -VFS_ENOSPC;
}
static int64_t zero_read(struct file *f, struct io_buf *b, uint64_t *off) {
    (void)f; (void)off;
    static const char zeros[CHUNK];
    size_t total = 0;
    while (iobuf_left(b) && total < MAX_PER_CALL) {
        size_t n = iobuf_left(b) < CHUNK ? iobuf_left(b) : CHUNK;
        if (iobuf_put(b, zeros, n) < 0) return total ? (int64_t)total : -VFS_EFAULT;
        total += n;
    }
    return (int64_t)total;
}
static int64_t mem_lseek(struct file *f, int64_t off, int whence) {
    (void)off; (void)whence;
    f->off = 0;
    return 0;                                    /* Linux: always succeeds, stays at 0 */
}

/* ---- /dev/random, /dev/urandom ---------------------------------------------------------
 * NOT cryptographic: xoshiro256** reseeded with the time-stamp counter on every read.
 * Enough for mktemp names and games; a CSPRNG (ChaCha20 + an entropy pool) is future work. */
static uint64_t rs[4];
static int rs_seeded;

static uint64_t rotl(uint64_t x, int k) { return (x << k) | (x >> (64 - k)); }
static uint64_t splitmix(uint64_t *x) {
    uint64_t z = (*x += 0x9e3779b97f4a7c15ull);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}
static void rnd_mix(uint64_t v) {
    uint64_t s = v ^ rs[0] ^ rotl(rs[3], 17);
    if (!rs_seeded) { s ^= 0x6b33365f72616e64ull; rs_seeded = 1; }
    for (int i = 0; i < 4; i++) rs[i] ^= splitmix(&s);
    if (!(rs[0] | rs[1] | rs[2] | rs[3])) rs[0] = 1;
}
static uint64_t rnd_next(void) {
    uint64_t r = rotl(rs[1] * 5, 7) * 9, t = rs[1] << 17;
    rs[2] ^= rs[0]; rs[3] ^= rs[1]; rs[1] ^= rs[2]; rs[0] ^= rs[3];
    rs[2] ^= t; rs[3] = rotl(rs[3], 45);
    return r;
}
static int64_t random_read(struct file *f, struct io_buf *b, uint64_t *off) {
    (void)f; (void)off;
    uint64_t buf[CHUNK / 8];
    size_t total = 0;
    rnd_mix(rdtsc());
    while (iobuf_left(b) && total < MAX_PER_CALL) {
        size_t n = iobuf_left(b) < CHUNK ? iobuf_left(b) : CHUNK;
        for (size_t i = 0; i < (n + 7) / 8; i++) buf[i] = rnd_next();
        if (iobuf_put(b, buf, n) < 0) return total ? (int64_t)total : -VFS_EFAULT;
        total += n;
    }
    return (int64_t)total;
}
static int64_t random_write(struct file *f, struct io_buf *b, uint64_t *off) {
    (void)f; (void)off;
    uint64_t buf[CHUNK / 8];
    size_t total = 0;
    while (iobuf_left(b)) {                      /* writing mixes the data into the state */
        size_t n = iobuf_left(b) < CHUNK ? iobuf_left(b) : CHUNK;
        memset(buf, 0, sizeof buf);
        if (iobuf_get(b, buf, n) < 0) return total ? (int64_t)total : -VFS_EFAULT;
        for (size_t i = 0; i < (n + 7) / 8; i++) rnd_mix(buf[i]);
        total += n;
    }
    return (int64_t)total;
}
void dev_random_bytes(void *out, size_t n) {
    rnd_mix(rdtsc());
    uint8_t *p = out;
    while (n) {
        uint64_t v = rnd_next();
        size_t k = n < 8 ? n : 8;
        memcpy(p, &v, k);
        p += k;
        n -= k;
    }
}

/* ---- /dev/kmsg: each write() becomes kernel log output ----------------------------- */
static int64_t kmsg_write(struct file *f, struct io_buf *b, uint64_t *off) {
    (void)f; (void)off;
    char buf[256];
    size_t total = 0;
    while (iobuf_left(b)) {
        size_t n = iobuf_left(b) < sizeof buf - 2 ? iobuf_left(b) : sizeof buf - 2;
        if (iobuf_get(b, buf, n) < 0) return total ? (int64_t)total : -VFS_EFAULT;
        total += n;
        if (!iobuf_left(b) && buf[n - 1] != '\n') buf[n++] = '\n';
        buf[n] = 0;
        kprintf("%s", buf);
    }
    return (int64_t)total;
}

static const struct file_ops null_fops = { .name = "null", .read = null_read, .write = sink_write, .lseek = mem_lseek };
static const struct file_ops zero_fops = { .name = "zero", .read = zero_read, .write = sink_write, .lseek = mem_lseek };
static const struct file_ops full_fops = { .name = "full", .read = zero_read, .write = full_write, .lseek = mem_lseek };
static const struct file_ops random_fops = { .name = "random", .read = random_read, .write = random_write, .lseek = mem_lseek };
static const struct file_ops kmsg_fops = { .name = "kmsg", .read = null_read, .write = kmsg_write };

/* ---- block devices --------------------------------------------------------------------
 * Byte-addressed access to a whole disk or partition. Requests are split into pieces of at
 * most 64 KiB; partial sectors at either end go through read-modify-write. Writing to a
 * device that holds a mounted filesystem is refused (EBUSY): it would corrupt it. */
#define BLK_CHUNK (64u * 1024)

static uint64_t blk_size(const struct block_device *d) { return d->sector_count * d->sector_size; }

static int64_t blk_rw(struct file *f, struct io_buf *b, uint64_t *off, int write) {
    struct block_device *d = f->priv;
    uint32_t ss = d->sector_size;
    uint64_t size = blk_size(d);
    if (write && d->read_only) return -VFS_EROFS;
    if (write && vfs_mount_of_device(d)) return -VFS_EBUSY;
    if (*off >= size) return write ? -VFS_ENOSPC : 0;
    uint8_t *buf = kmalloc(BLK_CHUNK);
    if (!buf) return -VFS_ENOMEM;
    int64_t total = 0, err = 0;
    while (iobuf_left(b) && *off < size) {
        uint64_t lba = *off / ss, in = *off % ss;
        size_t n = iobuf_left(b);
        if (n > size - *off) n = (size_t)(size - *off);
        if (n > BLK_CHUNK - in) n = BLK_CHUNK - (size_t)in;
        uint32_t nsec = (uint32_t)((in + n + ss - 1) / ss);
        int partial = in || (in + n) % ss;
        if (!write || partial) {
            if (block_read(d, lba, nsec, buf) < 0) { err = -VFS_EIO; break; }
        }
        if (write) {
            if (iobuf_get(b, buf + in, n) < 0) { err = -VFS_EFAULT; break; }
            if (block_write(d, lba, nsec, buf) < 0) { err = -VFS_EIO; break; }
        } else if (iobuf_put(b, buf + in, n) < 0) {
            err = -VFS_EFAULT;
            break;
        }
        *off += n;
        total += (int64_t)n;
    }
    kfree(buf);
    return total ? total : err;
}
static int64_t blk_read(struct file *f, struct io_buf *b, uint64_t *off) { return blk_rw(f, b, off, 0); }
static int64_t blk_write(struct file *f, struct io_buf *b, uint64_t *off) { return blk_rw(f, b, off, 1); }

static int64_t blk_lseek(struct file *f, int64_t off, int whence) {
    struct block_device *d = f->priv;
    int64_t base = whence == 0 ? 0 : whence == 1 ? (int64_t)f->off : whence == 2 ? (int64_t)blk_size(d) : -1;
    if (base < 0) return -VFS_EINVAL;
    if ((off > 0 && base > INT64_MAX - off) || base + off < 0) return -VFS_EINVAL;
    f->off = (uint64_t)(base + off);
    return (int64_t)f->off;
}

static int blk_ioctl(struct file *f, unsigned long cmd, unsigned long arg) {
    struct block_device *d = f->priv;
    uint64_t v64;
    int v;
    unsigned long vl;
    switch (cmd) {
    case K_BLKGETSIZE64:
        v64 = blk_size(d);
        return copy_to_user((void *)arg, &v64, 8) < 0 ? -VFS_EFAULT : 0;
    case K_BLKGETSIZE:
        vl = (unsigned long)(blk_size(d) / 512);
        return copy_to_user((void *)arg, &vl, sizeof vl) < 0 ? -VFS_EFAULT : 0;
    case K_BLKSSZGET:
        v = (int)d->sector_size;
        return copy_to_user((void *)arg, &v, sizeof v) < 0 ? -VFS_EFAULT : 0;
    }
    return -VFS_ENOTTY;
}

static const struct file_ops blk_fops = {
    .name = "block", .read = blk_read, .write = blk_write, .lseek = blk_lseek, .ioctl = blk_ioctl,
};

/* ---- the table ----------------------------------------------------------------------- */

/* Owners and modes (milestone 4; all nodes are owned by root): the memory devices are
 * for everybody; only root may write the kernel log; the console belongs to root, group
 * tty (0620, as on Linux), and so do the virtual consoles tty1..tty4 (they cannot be given
 * to the user logged in there, as Linux's login does: only root and group tty open them by
 * name); /dev/tty means "my terminal" and is 0666. Block devices are
 * 0600 (devfs.c): raw disk access is root's alone. Nodes cannot be chmod'ed or chown'ed. */
const struct chrdev_info dev_chr_table[] = {
    { "null",    DEV_MKDEV(1, 3),  0666, 0 },
    { "zero",    DEV_MKDEV(1, 5),  0666, 0 },
    { "full",    DEV_MKDEV(1, 7),  0666, 0 },
    { "random",  DEV_MKDEV(1, 8),  0666, 0 },
    { "urandom", DEV_MKDEV(1, 9),  0666, 0 },
    { "kmsg",    DEV_MKDEV(1, 11), 0644, 0 },
    { "tty",     DEV_MKDEV(5, 0),  0666, 0 },
    { "console", DEV_MKDEV(5, 1),  0620, DEV_GID_TTY },
    { "tty1",    DEV_MKDEV(4, 1),  0620, DEV_GID_TTY },
    { "tty2",    DEV_MKDEV(4, 2),  0620, DEV_GID_TTY },
    { "tty3",    DEV_MKDEV(4, 3),  0620, DEV_GID_TTY },
    { "tty4",    DEV_MKDEV(4, 4),  0620, DEV_GID_TTY },
    { 0, 0, 0, 0 },
};

int dev_open(uint32_t rdev, int is_blk, struct file *f) {
    if (is_blk) {
        if (DEV_MAJOR(rdev) != DEV_BLOCK_MAJOR) return -VFS_ENXIO;
        struct block_device *d = block_get((int)DEV_MINOR(rdev));
        if (!d) return -VFS_ENXIO;
        f->ops = &blk_fops;
        f->priv = d;
        return 0;
    }
    switch (rdev) {
    case DEV_MKDEV(1, 3): f->ops = &null_fops; return 0;
    case DEV_MKDEV(1, 5): f->ops = &zero_fops; return 0;
    case DEV_MKDEV(1, 7): f->ops = &full_fops; return 0;
    case DEV_MKDEV(1, 8): case DEV_MKDEV(1, 9): f->ops = &random_fops; return 0;
    case DEV_MKDEV(1, 11): f->ops = &kmsg_fops; return 0;
    case DEV_MKDEV(5, 0):
        return tty_open_ctty(f);          /* "my controlling terminal" */
    case DEV_MKDEV(5, 1):
        return tty_open_console(f);       /* the console = tty1 */
    }
    if (DEV_MAJOR(rdev) == 4) return tty_open_vt(f, (int)DEV_MINOR(rdev));
    return -VFS_ENXIO;
}
