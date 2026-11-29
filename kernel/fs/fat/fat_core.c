/* fat_core.c - FAT32 for kern36's /boot. See fat.h for what is supported.
 *
 * On-disk structures (Microsoft "FAT: General Overview of On-Disk Format" 1.03, the
 * "FAT32 File System Specification"; section numbers below refer to it):
 *   sector 0        boot sector with the BIOS Parameter Block (BPB, section 3)
 *   reserved area   ... FSInfo (section 5: free cluster count and next-free hint)
 *   FAT #1, FAT #2  one 32-bit entry per cluster (28 bits used, section 4): 0 free,
 *                   2..0x0FFFFFF6 next cluster, >= 0x0FFFFFF8 end of chain
 *   data area       clusters 2, 3, ...; directories are files of 32-byte entries
 * A directory entry (section 6) holds an 8.3 "short" name, attributes, the first cluster
 * and the size. A long name is stored in extra entries placed just before it (attribute
 * 0x0F), 13 UTF-16 characters each, last part first, each with a checksum of the short
 * name (section 7).
 *
 * Inode numbers: FAT has no inodes. The first time an entry is seen it gets a number from
 * a counter, remembered with the entry's location (directory start cluster + byte offset)
 * in an in-memory table, so numbers stay stable while mounted, also across rename.
 *
 * Write ordering (what a crash can leave behind; fsck.fat repairs all of it):
 *   - file data is written before the FAT entries that link it, and the FAT before the
 *     directory entry that records the size: a crash loses the new data, never exposes
 *     garbage;
 *   - delete: the directory entry is marked deleted first, the clusters freed after: a
 *     crash leaves lost clusters, never a name pointing at free space;
 *   - rename onto an existing name rewrites the TARGET's directory entry in place (one
 *     sector write) to point at the source's clusters, then deletes the source entry,
 *     then frees the target's old clusters. At every moment the target name refers to
 *     either the complete old or the complete new file. A crash after the first write
 *     leaves two names for the new clusters (fsck.fat: "cross-linked") and the old
 *     clusters lost; after the second, only the lost clusters.
 * The FAT is cached (a few sectors, write-back) and written to every FAT copy at the end of
 * each operation; FSInfo is updated on sync/unmount. */
#include "fat.h"

#ifdef KFS_KERNEL
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/string.h>
#define F_MALLOC(n) kmalloc(n)
#define F_ZALLOC(n) kzalloc(n)
#define F_FREE(p) kfree(p)
#define F_LOG(...) kprintf(__VA_ARGS__)
#else
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define F_MALLOC(n) malloc(n)
#define F_ZALLOC(n) calloc(1, n)
#define F_FREE(p) free(p)
#define F_LOG(...) fprintf(stderr, __VA_ARGS__)
#endif

enum { E_PERM = 1, E_NOENT = 2, E_IO = 5, E_NOMEM = 12, E_BUSY = 16, E_EXIST = 17, E_NOTDIR = 20,
       E_ISDIR = 21, E_INVAL = 22, E_FBIG = 27, E_NOSPC = 28, E_ROFS = 30, E_NAMETOOLONG = 36,
       E_NOTEMPTY = 39 };

#define ATTR_RO 0x01
#define ATTR_HIDDEN 0x02
#define ATTR_SYS 0x04
#define ATTR_VOL 0x08
#define ATTR_DIR 0x10
#define ATTR_ARCH 0x20
#define ATTR_LFN 0x0F
#define EOC 0x0FFFFFFFu
#define FAT_CACHE 8

struct node {
    uint64_t ino, parent;
    uint32_t dclus;      /* first cluster of the directory holding the entry (0: none, root) */
    uint32_t eoff;       /* byte offset of the 8.3 entry in that directory */
    uint32_t clus, size;
    uint8_t attr;
    int holds, live;
    uint32_t cur_idx, cur_clus;   /* chain cursor: cluster number cur_clus is index cur_idx */
};

struct fcache { uint32_t sec; int valid, dirty; uint32_t lru; uint8_t *buf; };

struct fat_fs {
    struct fat_blockdev dev;
    int ro;
    uint32_t bps, dps;            /* bytes per FS sector; device sectors per FS sector */
    uint32_t spc, csize;          /* sectors per cluster, bytes per cluster */
    uint32_t rsvd, nfats, fatsz;
    uint32_t root_clus, fsinfo;
    uint64_t data_start;          /* FS sector of cluster 2 */
    uint32_t nclus;               /* clusters 2 .. nclus + 1 exist */
    uint32_t free_count, next_free;
    struct fcache fc[FAT_CACHE];
    uint32_t tick;
    struct node *nodes;
    size_t nnodes, cap;
    uint64_t next_ino;
    uint8_t *cbuf, *dbuf, *sbuf;  /* cluster (data), cluster (directories), one sector */
    uint64_t (*now)(void);
    char label[12];
};

/* ---- little helpers ---------------------------------------------------------------------- */
static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void wr32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static int lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static int upper(int c) { return c >= 'a' && c <= 'z' ? c - 32 : c; }

static int rd_sec(struct fat_fs *fs, uint64_t sec, uint32_t n, void *buf) {
    return fs->dev.read(fs->dev.ctx, sec * fs->dps, n * fs->dps, buf) < 0 ? -E_IO : 0;
}
static int wr_sec(struct fat_fs *fs, uint64_t sec, uint32_t n, const void *buf) {
    if (fs->ro) return -E_ROFS;
    return fs->dev.write(fs->dev.ctx, sec * fs->dps, n * fs->dps, buf) < 0 ? -E_IO : 0;
}
static uint64_t clus_sec(struct fat_fs *fs, uint32_t c) { return fs->data_start + (uint64_t)(c - 2) * fs->spc; }
static int valid_clus(struct fat_fs *fs, uint32_t c) { return c >= 2 && c <= fs->nclus + 1; }

/* ---- the FAT ------------------------------------------------------------------------------- */
static int fc_flush(struct fat_fs *fs) {
    for (int i = 0; i < FAT_CACHE; i++) {
        struct fcache *c = &fs->fc[i];
        if (!c->valid || !c->dirty) continue;
        for (uint32_t k = 0; k < fs->nfats; k++) {        /* every copy of the FAT */
            int r = wr_sec(fs, fs->rsvd + (uint64_t)k * fs->fatsz + c->sec, 1, c->buf);
            if (r < 0) return r;
        }
        c->dirty = 0;
    }
    return 0;
}

static int fc_get(struct fat_fs *fs, uint32_t sec, uint8_t **out) {
    struct fcache *victim = 0;
    for (int i = 0; i < FAT_CACHE; i++) {
        struct fcache *c = &fs->fc[i];
        if (c->valid && c->sec == sec) { c->lru = ++fs->tick; *out = c->buf; return 0; }
        if (!victim || !c->valid || (victim->valid && c->lru < victim->lru)) victim = c;
    }
    if (victim->valid && victim->dirty) {
        for (uint32_t k = 0; k < fs->nfats; k++) {
            int r = wr_sec(fs, fs->rsvd + (uint64_t)k * fs->fatsz + victim->sec, 1, victim->buf);
            if (r < 0) return r;
        }
    }
    victim->valid = 0;
    victim->dirty = 0;
    int r = rd_sec(fs, fs->rsvd + sec, 1, victim->buf);
    if (r < 0) return r;
    victim->valid = 1;
    victim->sec = sec;
    victim->lru = ++fs->tick;
    *out = victim->buf;
    return 0;
}

static int fat_get(struct fat_fs *fs, uint32_t c, uint32_t *v) {
    uint8_t *b;
    uint64_t byte = (uint64_t)c * 4;
    int r = fc_get(fs, (uint32_t)(byte / fs->bps), &b);
    if (r < 0) return r;
    *v = rd32(b + byte % fs->bps) & 0x0FFFFFFF;
    return 0;
}

static int fat_set(struct fat_fs *fs, uint32_t c, uint32_t v) {
    uint8_t *b;
    uint64_t byte = (uint64_t)c * 4;
    uint32_t sec = (uint32_t)(byte / fs->bps);
    int r = fc_get(fs, sec, &b);
    if (r < 0) return r;
    uint8_t *p = b + byte % fs->bps;
    wr32(p, (rd32(p) & 0xF0000000u) | (v & 0x0FFFFFFF));   /* keep the reserved top 4 bits */
    for (int i = 0; i < FAT_CACHE; i++) if (fs->fc[i].valid && fs->fc[i].sec == sec) fs->fc[i].dirty = 1;
    return 0;
}

/* next cluster of c: *next = 0 at the end of the chain; -EIO for a damaged chain */
static int fat_next(struct fat_fs *fs, uint32_t c, uint32_t *next) {
    uint32_t v;
    int r = fat_get(fs, c, &v);
    if (r < 0) return r;
    if (v >= 0x0FFFFFF8) { *next = 0; return 0; }
    if (!valid_clus(fs, v)) {
        F_LOG("fat: damaged cluster chain (cluster %u points to %#x); run fsck.fat\n", c, v);
        return -E_IO;
    }
    *next = v;
    return 0;
}

static int alloc_clus(struct fat_fs *fs, uint32_t *out) {
    if (!fs->free_count) return -E_NOSPC;
    uint32_t start = valid_clus(fs, fs->next_free) ? fs->next_free : 2;
    uint32_t c = start;
    for (uint32_t n = 0; n < fs->nclus; n++) {
        uint32_t v;
        int r = fat_get(fs, c, &v);
        if (r < 0) return r;
        if (v == 0) {
            if ((r = fat_set(fs, c, EOC)) < 0) return r;
            fs->free_count--;
            fs->next_free = c + 1 > fs->nclus + 1 ? 2 : c + 1;
            *out = c;
            return 0;
        }
        c = c + 1 > fs->nclus + 1 ? 2 : c + 1;
    }
    fs->free_count = 0;
    return -E_NOSPC;
}

static int free_chain(struct fat_fs *fs, uint32_t c) {
    for (uint32_t n = 0; c && n <= fs->nclus; n++) {
        uint32_t next;
        int r = fat_next(fs, c, &next);
        if (r < 0) return r;
        if ((r = fat_set(fs, c, 0)) < 0) return r;
        fs->free_count++;
        c = next;
    }
    return 0;
}

/* Cluster number idx (0-based) of the chain starting at first; *out = 0 if the chain is
 * shorter. The node's cursor makes sequential access O(1) per cluster. */
static int clus_at(struct fat_fs *fs, struct node *n, uint32_t first, uint32_t idx, uint32_t *out) {
    uint32_t c = first, i = 0;
    if (n && n->cur_clus && n->cur_idx <= idx) { c = n->cur_clus; i = n->cur_idx; }
    while (c && i < idx) {
        int r = fat_next(fs, c, &c);
        if (r < 0) return r;
        i++;
        if (i > fs->nclus) return -E_IO;
    }
    if (n && c) { n->cur_clus = c; n->cur_idx = idx; }
    *out = c;
    return 0;
}

/* ---- time -------------------------------------------------------------------------------- */
static int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}
static void civil_from_days(int64_t z, int *y, unsigned *m, unsigned *d) {
    z += 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t yy = (int64_t)yoe + era * 400;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    *d = doy - (153 * mp + 2) / 5 + 1;
    *m = mp < 10 ? mp + 3 : mp - 9;
    *y = (int)(yy + (*m <= 2));
}
static uint64_t dos_to_ns(uint16_t date, uint16_t time) {
    if (!date) return 0;
    int64_t days = days_from_civil(1980 + (date >> 9), (date >> 5) & 15 ? (date >> 5) & 15 : 1, date & 31 ? date & 31 : 1);
    int64_t s = days * 86400 + (time >> 11) * 3600 + ((time >> 5) & 63) * 60 + (time & 31) * 2;
    return s < 0 ? 0 : (uint64_t)s * 1000000000ull;
}
static void ns_to_dos(uint64_t ns, uint16_t *date, uint16_t *time) {
    uint64_t s = ns / 1000000000ull;
    if (s < 315532800ull) s = 315532800ull;            /* 1980-01-01, the FAT epoch */
    int y; unsigned m, d;
    civil_from_days((int64_t)(s / 86400), &y, &m, &d);
    if (y > 2107) { y = 2107; m = 12; d = 31; }
    uint32_t t = (uint32_t)(s % 86400);
    *date = (uint16_t)((y - 1980) << 9 | m << 5 | d);
    *time = (uint16_t)((t / 3600) << 11 | ((t / 60) % 60) << 5 | (t % 60) / 2);
}
static uint64_t now_ns(struct fat_fs *fs) { return fs->now ? fs->now() : 0; }

/* ---- nodes -------------------------------------------------------------------------------- */
static struct node *node_get(struct fat_fs *fs, uint64_t ino) {
    for (size_t i = 0; i < fs->nnodes; i++) if (fs->nodes[i].live && fs->nodes[i].ino == ino) return &fs->nodes[i];
    return 0;
}
static struct node *node_at(struct fat_fs *fs, uint32_t dclus, uint32_t eoff) {
    for (size_t i = 0; i < fs->nnodes; i++)
        if (fs->nodes[i].live && fs->nodes[i].ino != FAT_ROOT_INO && fs->nodes[i].dclus == dclus && fs->nodes[i].eoff == eoff)
            return &fs->nodes[i];
    return 0;
}
static struct node *node_new(struct fat_fs *fs) {
    for (size_t i = 0; i < fs->nnodes; i++)
        if (!fs->nodes[i].live && !fs->nodes[i].holds) { memset(&fs->nodes[i], 0, sizeof fs->nodes[i]); return &fs->nodes[i]; }
    if (fs->nnodes == fs->cap) {
        size_t nc = fs->cap ? fs->cap * 2 : 64;
        struct node *n = F_MALLOC(nc * sizeof *n);
        if (!n) return 0;
        if (fs->nodes) { memcpy(n, fs->nodes, fs->nnodes * sizeof *n); F_FREE(fs->nodes); }
        fs->nodes = n;
        fs->cap = nc;
    }
    struct node *n = &fs->nodes[fs->nnodes++];
    memset(n, 0, sizeof *n);
    return n;
}

/* ---- directory entries -------------------------------------------------------------------- */
struct dent {
    char name[FAT_NAME_MAX + 1];  /* long name if valid, else the short name */
    char sname[13];               /* the 8.3 name as text */
    uint8_t raw[32];              /* the 8.3 entry */
    uint32_t eoff;                /* its offset in the directory */
    uint32_t first;               /* offset of its first (long-name) slot */
    int is_dot;
};

/* Read the 32-byte entry at offset off of directory dclus (via dbuf, one cluster). */
struct dpos { uint32_t idx, clus; int loaded; };

static int dir_load(struct fat_fs *fs, uint32_t dclus, uint32_t idx, struct dpos *p) {
    if (p->loaded && p->idx == idx) return p->clus ? 1 : 0;
    uint32_t c;
    int r = clus_at(fs, 0, dclus, idx, &c);
    if (r < 0) return r;
    p->idx = idx;
    p->clus = c;
    p->loaded = 1;
    if (!c) return 0;
    r = rd_sec(fs, clus_sec(fs, c), fs->spc, fs->dbuf);
    if (r < 0) { p->loaded = 0; return r; }
    return 1;
}

static int write_entry(struct fat_fs *fs, uint32_t dclus, uint32_t eoff, const uint8_t ent[32]) {
    uint32_t c;
    int r = clus_at(fs, 0, dclus, eoff / fs->csize, &c);
    if (r < 0) return r;
    if (!c) return -E_IO;
    uint64_t sec = clus_sec(fs, c) + (eoff % fs->csize) / fs->bps;
    if ((r = rd_sec(fs, sec, 1, fs->sbuf)) < 0) return r;
    memcpy(fs->sbuf + eoff % fs->bps, ent, 32);
    return wr_sec(fs, sec, 1, fs->sbuf);
}

static int read_entry(struct fat_fs *fs, uint32_t dclus, uint32_t eoff, uint8_t ent[32]) {
    uint32_t c;
    int r = clus_at(fs, 0, dclus, eoff / fs->csize, &c);
    if (r < 0) return r;
    if (!c) return -E_IO;
    uint64_t sec = clus_sec(fs, c) + (eoff % fs->csize) / fs->bps;
    if ((r = rd_sec(fs, sec, 1, fs->sbuf)) < 0) return r;
    memcpy(ent, fs->sbuf + eoff % fs->bps, 32);
    return 0;
}

static uint8_t sfn_checksum(const uint8_t *n) {
    uint8_t s = 0;
    for (int i = 0; i < 11; i++) s = (uint8_t)(((s & 1) << 7) + (s >> 1) + n[i]);
    return s;
}

static void sfn_text(const uint8_t *e, char out[13]) {
    int k = 0;
    uint8_t nt = e[12];
    for (int i = 0; i < 8 && e[i] != ' '; i++) {
        int c = i == 0 && e[0] == 0x05 ? 0xE5 : e[i];
        if (c > 0x7E) c = '_';
        out[k++] = (char)(nt & 0x08 ? lower(c) : c);
    }
    if (e[8] != ' ') {
        out[k++] = '.';
        for (int i = 8; i < 11 && e[i] != ' '; i++) {
            int c = e[i] > 0x7E ? '_' : e[i];
            out[k++] = (char)(nt & 0x10 ? lower(c) : c);
        }
    }
    out[k] = 0;
}

/* UTF-16 unit(s) -> UTF-8 (surrogate pairs combined; lone surrogates become '?') */
static int utf16_to_utf8(const uint16_t *u, int n, char *out, int cap) {
    int k = 0;
    for (int i = 0; i < n; i++) {
        uint32_t c = u[i];
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < n && u[i + 1] >= 0xDC00 && u[i + 1] <= 0xDFFF) {
            c = 0x10000 + ((c - 0xD800) << 10) + (u[i + 1] - 0xDC00);
            i++;
        } else if (c >= 0xD800 && c <= 0xDFFF) c = '?';
        if (c == '/' || c == 0) c = '?';
        int need = c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
        if (k + need >= cap) return -1;
        if (need == 1) out[k++] = (char)c;
        else if (need == 2) { out[k++] = (char)(0xC0 | c >> 6); out[k++] = (char)(0x80 | (c & 63)); }
        else if (need == 3) { out[k++] = (char)(0xE0 | c >> 12); out[k++] = (char)(0x80 | ((c >> 6) & 63)); out[k++] = (char)(0x80 | (c & 63)); }
        else { out[k++] = (char)(0xF0 | c >> 18); out[k++] = (char)(0x80 | ((c >> 12) & 63)); out[k++] = (char)(0x80 | ((c >> 6) & 63)); out[k++] = (char)(0x80 | (c & 63)); }
    }
    out[k] = 0;
    return k;
}

/* UTF-8 -> UTF-16; -1 on invalid UTF-8 or more than 255 units */
static int utf8_to_utf16(const char *s, uint16_t *u) {
    int n = 0;
    const uint8_t *p = (const uint8_t *)s;
    while (*p) {
        uint32_t c;
        int len;
        if (*p < 0x80) { c = *p; len = 1; }
        else if ((*p & 0xE0) == 0xC0) { c = *p & 0x1F; len = 2; }
        else if ((*p & 0xF0) == 0xE0) { c = *p & 0x0F; len = 3; }
        else if ((*p & 0xF8) == 0xF0) { c = *p & 0x07; len = 4; }
        else return -1;
        for (int i = 1; i < len; i++) { if ((p[i] & 0xC0) != 0x80) return -1; c = c << 6 | (p[i] & 0x3F); }
        p += len;
        if (c >= 0x10000) {
            if (n + 2 > 255) return -1;
            c -= 0x10000;
            u[n++] = (uint16_t)(0xD800 + (c >> 10));
            u[n++] = (uint16_t)(0xDC00 + (c & 0x3FF));
        } else {
            if (n + 1 > 255) return -1;
            u[n++] = (uint16_t)c;
        }
    }
    return n;
}

/* Scan state: walks the directory entry by entry, assembling long names. */
struct dscan {
    uint32_t dclus, off;
    struct dpos pos;
    uint16_t lfn[260];
    int lfn_ord, lfn_count;       /* next expected ordinal, total slots */
    uint8_t lfn_sum;
    uint32_t lfn_first;
};

/* 1 with *d filled, 0 at the end of the directory, <0 error. Deleted entries, volume labels
 * and orphaned long-name pieces are skipped. */
static int dscan_next(struct fat_fs *fs, struct dscan *s, struct dent *d) {
    for (;;) {
        uint32_t idx = s->off / fs->csize;
        int r = dir_load(fs, s->dclus, idx, &s->pos);
        if (r <= 0) return r;
        const uint8_t *e = fs->dbuf + s->off % fs->csize;
        uint32_t here = s->off;
        s->off += 32;
        if (e[0] == 0x00) return 0;                       /* end of directory */
        if (e[0] == 0xE5) { s->lfn_ord = 0; continue; }
        if ((e[11] & 0x3F) == ATTR_LFN) {
            int ord = e[0] & 0x1F;
            if (e[0] & 0x40) {
                if (ord < 1 || ord > 20) { s->lfn_ord = 0; continue; }
                s->lfn_count = ord;
                s->lfn_ord = ord;
                s->lfn_sum = e[13];
                s->lfn_first = here;
                for (int i = 0; i < 260; i++) s->lfn[i] = 0xFFFF;
            } else if (!s->lfn_ord || ord != s->lfn_ord || e[13] != s->lfn_sum) { s->lfn_ord = 0; continue; }
            static const int pos[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
            for (int i = 0; i < 13; i++) s->lfn[(ord - 1) * 13 + i] = rd16(e + pos[i]);
            s->lfn_ord = ord - 1;
            if (s->lfn_ord == 0) s->lfn_ord = -1;          /* complete: waiting for the 8.3 entry */
            continue;
        }
        if (e[11] & ATTR_VOL) { s->lfn_ord = 0; continue; }
        memcpy(d->raw, e, 32);
        d->eoff = here;
        sfn_text(e, d->sname);
        d->is_dot = e[0] == '.' && (e[1] == ' ' || (e[1] == '.' && e[2] == ' '));
        int have_lfn = s->lfn_ord == -1 && sfn_checksum(e) == s->lfn_sum;
        d->first = have_lfn ? s->lfn_first : here;
        s->lfn_ord = 0;
        if (have_lfn) {
            int n = 0;
            while (n < s->lfn_count * 13 && s->lfn[n] != 0x0000 && s->lfn[n] != 0xFFFF) n++;
            if (n == 0 || utf16_to_utf8(s->lfn, n, d->name, sizeof d->name) < 0) have_lfn = 0;
        }
        if (!have_lfn) memcpy(d->name, d->sname, 13);
        return 1;
    }
}

static int name_eq(const char *a, const char *b) {
    while (*a && *b) { if (lower((unsigned char)*a) != lower((unsigned char)*b)) return 0; a++; b++; }
    return *a == *b;
}

static uint32_t ent_clus(const uint8_t *e) { return (uint32_t)rd16(e + 20) << 16 | rd16(e + 26); }

/* Find name in directory node dir. 1 found (d filled), 0 not found, <0 error. */
static int dir_find(struct fat_fs *fs, struct node *dir, const char *name, struct dent *d) {
    struct dscan s;
    memset(&s, 0, sizeof s);
    s.dclus = dir->clus;
    int r;
    while ((r = dscan_next(fs, &s, d)) == 1) {
        if (d->is_dot) continue;
        if (name_eq(d->name, name) || name_eq(d->sname, name)) return 1;
    }
    return r;
}

static struct node *node_for(struct fat_fs *fs, struct node *dir, const struct dent *d) {
    struct node *n = node_at(fs, dir->clus, d->eoff);
    if (n) return n;
    uint64_t parent = dir->ino;           /* (careful: node_new may move dir) */
    uint32_t dclus = dir->clus;
    n = node_new(fs);
    if (!n) return 0;
    n->ino = fs->next_ino++;
    n->parent = parent;
    n->dclus = dclus;
    n->eoff = d->eoff;
    n->clus = ent_clus(d->raw);
    n->size = rd32(d->raw + 28);
    n->attr = d->raw[11];
    n->live = 1;
    if (n->attr & ATTR_DIR) n->size = 0;
    return n;
}

/* ---- mounting -------------------------------------------------------------------------------- */
static int parse_bpb(const uint8_t *b, uint32_t dev_ss, uint64_t dev_sectors, struct fat_fs *fs) {
    if (b[510] != 0x55 || b[511] != 0xAA) return -E_INVAL;
    uint32_t bps = rd16(b + 11), spc = b[13], rsvd = rd16(b + 14), nfats = b[16];
    uint32_t rootents = rd16(b + 17), fatsz16 = rd16(b + 22), fatsz32 = rd32(b + 36);
    uint64_t tot = rd16(b + 19) ? rd16(b + 19) : rd32(b + 32);
    if (bps != 512 && bps != 1024 && bps != 2048 && bps != 4096) return -E_INVAL;
    if (!spc || (spc & (spc - 1)) || (uint64_t)spc * bps > 65536) return -E_INVAL;
    if (!rsvd || !nfats || nfats > 4) return -E_INVAL;
    if (fatsz16 || rootents || !fatsz32) return -E_NOTDIR;   /* FAT12/16: not this driver */
    if (bps % dev_ss) return -E_INVAL;                          /* FS sector smaller than device's */
    if (tot * (bps / dev_ss) > dev_sectors) return -E_INVAL;
    uint64_t data = rsvd + (uint64_t)nfats * fatsz32;
    if (data >= tot) return -E_INVAL;
    uint64_t nclus = (tot - data) / spc;
    if (nclus < 1 || nclus > 0x0FFFFFF5) return -E_INVAL;
    if ((uint64_t)fatsz32 * bps / 4 < nclus + 2) return -E_INVAL;   /* FAT too small */
    if (fs) {
        fs->bps = bps; fs->dps = bps / dev_ss; fs->spc = spc; fs->csize = spc * bps;
        fs->rsvd = rsvd; fs->nfats = nfats; fs->fatsz = fatsz32;
        fs->root_clus = rd32(b + 44); fs->fsinfo = rd16(b + 48);
        fs->data_start = data; fs->nclus = (uint32_t)nclus;
        memcpy(fs->label, b + 71, 11);
        fs->label[11] = 0;
        for (int i = 10; i >= 0 && fs->label[i] == ' '; i--) fs->label[i] = 0;
        if (!valid_clus(fs, fs->root_clus)) return -E_INVAL;
    }
    return 0;
}

int fat_probe(const struct fat_blockdev *dev) {
    if (!dev->sector_size || dev->sector_size > 4096) return -E_INVAL;
    uint8_t *b = F_MALLOC(dev->sector_size < 512 ? 512 : dev->sector_size);
    if (!b) return -E_NOMEM;
    int r = dev->read(dev->ctx, 0, 1, b) < 0 ? -E_IO : parse_bpb(b, dev->sector_size, dev->sector_count, 0);
    F_FREE(b);
    return r;
}

void fat_set_clock(struct fat_fs *fs, uint64_t (*now)(void)) { fs->now = now; }

static void fs_free(struct fat_fs *fs) {
    for (int i = 0; i < FAT_CACHE; i++) F_FREE(fs->fc[i].buf);
    F_FREE(fs->nodes);
    F_FREE(fs->cbuf);
    F_FREE(fs->dbuf);
    F_FREE(fs->sbuf);
    F_FREE(fs);
}

int fat_mount(const struct fat_blockdev *dev, int ro, struct fat_fs **out) {
    struct fat_fs *fs = F_ZALLOC(sizeof *fs);
    if (!fs) return -E_NOMEM;
    fs->dev = *dev;
    fs->ro = ro;
    uint8_t *b = F_MALLOC(dev->sector_size);
    if (!b) { F_FREE(fs); return -E_NOMEM; }
    int r = dev->read(dev->ctx, 0, 1, b) < 0 ? -E_IO : parse_bpb(b, dev->sector_size, dev->sector_count, fs);
    F_FREE(b);
    if (r < 0) {
        if (r == -E_NOTDIR) F_LOG("fat: FAT12/FAT16 volumes are not supported (FAT32 only)\n");
        F_FREE(fs);
        return r == -E_NOTDIR ? -E_INVAL : r;
    }
    fs->cbuf = F_MALLOC(fs->csize);
    fs->dbuf = F_MALLOC(fs->csize);
    fs->sbuf = F_MALLOC(fs->bps);
    for (int i = 0; i < FAT_CACHE; i++) fs->fc[i].buf = F_MALLOC(fs->bps);
    int oom = !fs->cbuf || !fs->dbuf || !fs->sbuf;
    for (int i = 0; i < FAT_CACHE; i++) oom |= !fs->fc[i].buf;
    if (oom) { fs_free(fs); return -E_NOMEM; }
    /* free clusters: count them (FSInfo's count is only a hint, section 5) */
    uint32_t per = 64, total = (fs->nclus + 2 + fs->bps / 4 - 1) / (fs->bps / 4);
    uint8_t *tmp = F_MALLOC((size_t)per * fs->bps);
    if (!tmp) { fs_free(fs); return -E_NOMEM; }
    uint32_t freec = 0, first_free = 0;
    for (uint32_t s = 0; s < total && r == 0; s += per) {
        uint32_t n = total - s < per ? total - s : per;
        r = rd_sec(fs, fs->rsvd + s, n, tmp);
        for (uint32_t i = 0; r == 0 && i < n * fs->bps / 4; i++) {
            uint32_t c = (s * fs->bps) / 4 + i;
            if (c < 2 || c > fs->nclus + 1) continue;
            if ((rd32(tmp + i * 4) & 0x0FFFFFFF) == 0) { freec++; if (!first_free) first_free = c; }
        }
    }
    F_FREE(tmp);
    if (r < 0) { fs_free(fs); return r; }
    fs->free_count = freec;
    fs->next_free = first_free ? first_free : 2;
    struct node *root = node_new(fs);
    if (!root) { fs_free(fs); return -E_NOMEM; }
    root->ino = FAT_ROOT_INO;
    root->parent = FAT_ROOT_INO;
    root->clus = fs->root_clus;
    root->attr = ATTR_DIR;
    root->live = 1;
    fs->next_ino = 2;
    *out = fs;
    return 0;
}

int fat_sync(struct fat_fs *fs) {
    if (fs->ro) return 0;
    int r = fc_flush(fs);
    if (r < 0) return r;
    if (fs->fsinfo && fs->fsinfo < fs->rsvd) {
        if ((r = rd_sec(fs, fs->fsinfo, 1, fs->sbuf)) < 0) return r;
        if (rd32(fs->sbuf) == 0x41615252 && rd32(fs->sbuf + 484) == 0x61417272) {
            wr32(fs->sbuf + 488, fs->free_count);
            wr32(fs->sbuf + 492, fs->next_free);
            if ((r = wr_sec(fs, fs->fsinfo, 1, fs->sbuf)) < 0) return r;
        }
    }
    if (fs->dev.flush && fs->dev.flush(fs->dev.ctx) < 0) return -E_IO;
    return 0;
}

int fat_unmount(struct fat_fs *fs) {
    int r = fat_sync(fs);
    fs_free(fs);
    return r;
}

int fat_statfs(struct fat_fs *fs, struct fat_statfs *o) {
    o->cluster_size = fs->csize;
    o->total_clusters = fs->nclus;
    o->free_clusters = fs->free_count;
    memcpy(o->label, fs->label, 12);
    return 0;
}

/* ---- names --------------------------------------------------------------------------------- */
static int sfn_char_ok(int c) {
    if (c >= 'A' && c <= 'Z') return 1;
    if (c >= '0' && c <= '9') return 1;
    return c && strchr("!#$%&'()-@^_`{}~", c) != 0;
}

/* Is name exactly representable as 8.3 (with the NT lower-case flags)? Fills sfn/flags. */
static int as_sfn(const char *name, uint8_t sfn[11], uint8_t *flags) {
    const char *dot = strchr(name, '.');
    size_t bl = dot ? (size_t)(dot - name) : strlen(name), el = dot ? strlen(dot + 1) : 0;
    if (bl < 1 || bl > 8 || el > 3 || (dot && (el == 0 || strchr(dot + 1, '.')))) return 0;
    int bup = 0, blo = 0, eup = 0, elo = 0;
    memset(sfn, ' ', 11);
    for (size_t i = 0; i < bl; i++) {
        int c = (unsigned char)name[i];
        if (c >= 'a' && c <= 'z') blo = 1; else if (c >= 'A' && c <= 'Z') bup = 1;
        if (!sfn_char_ok(upper(c))) return 0;
        sfn[i] = (uint8_t)upper(c);
    }
    for (size_t i = 0; i < el; i++) {
        int c = (unsigned char)dot[1 + i];
        if (c >= 'a' && c <= 'z') elo = 1; else if (c >= 'A' && c <= 'Z') eup = 1;
        if (!sfn_char_ok(upper(c))) return 0;
        sfn[8 + i] = (uint8_t)upper(c);
    }
    if ((bup && blo) || (eup && elo)) return 0;      /* mixed case needs a long name */
    if (sfn[0] == 0xE5) sfn[0] = 0x05;
    *flags = (uint8_t)((blo ? 0x08 : 0) | (elo ? 0x10 : 0));
    return 1;
}

static int name_valid(const char *name) {
    size_t n = strlen(name);
    if (n == 0 || n > FAT_NAME_MAX) return n ? -E_NAMETOOLONG : -E_INVAL;
    if (!strcmp(name, ".") || !strcmp(name, "..")) return -E_INVAL;
    for (const char *p = name; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c < 0x20 || strchr("\"*/:<>?\\|", c)) return -E_INVAL;
    }
    if (name[n - 1] == '.' || name[n - 1] == ' ') return -E_INVAL;   /* Windows would strip them */
    return 0;
}

/* A unique 8.3 alias "BASIS~N.EXT" for a long name (section 7.2, simplified). */
static int make_alias(struct fat_fs *fs, struct node *dir, const char *name, uint8_t sfn[11]) {
    char base[9], ext[4];
    int bl = 0, el = 0;
    const char *dot = 0;
    for (const char *p = name; *p; p++) if (*p == '.') dot = p;
    if (dot == name) dot = 0;                       /* ".profile": no extension */
    for (const char *p = name; *p && p != dot && bl < 8; p++) {
        int c = (unsigned char)*p;
        if (c == '.' || c == ' ') continue;
        base[bl++] = (char)(c > 0x7E ? '_' : sfn_char_ok(upper(c)) ? upper(c) : '_');
    }
    if (dot) for (const char *p = dot + 1; *p && el < 3; p++) {
        int c = (unsigned char)*p;
        if (c == ' ') continue;
        ext[el++] = (char)(c > 0x7E ? '_' : sfn_char_ok(upper(c)) ? upper(c) : '_');
    }
    if (!bl) base[bl++] = '_';
    for (uint32_t n = 1; n < 1000000; n++) {
        char num[8];
        int nl = 0;
        for (uint32_t v = n; v; v /= 10) num[nl++] = (char)('0' + v % 10);
        int keep = bl < 8 - (nl + 1) ? bl : 8 - (nl + 1);
        memset(sfn, ' ', 11);
        memcpy(sfn, base, (size_t)keep);
        sfn[keep] = '~';
        for (int i = 0; i < nl; i++) sfn[keep + 1 + i] = (uint8_t)num[nl - 1 - i];
        memcpy(sfn + 8, ext, (size_t)el);
        /* unique in the directory? */
        struct dscan s;
        struct dent d;
        memset(&s, 0, sizeof s);
        s.dclus = dir->clus;
        int r, clash = 0;
        while ((r = dscan_next(fs, &s, &d)) == 1) if (!memcmp(d.raw, sfn, 11)) { clash = 1; break; }
        if (r < 0) return r;
        if (!clash) return 0;
    }
    return -E_EXIST;
}

/* Find `count` consecutive free slots in dir (extending it with a zeroed cluster when
 * needed); returns the offset of the first. */
static int find_slots(struct fat_fs *fs, struct node *dir, int count, uint32_t *out) {
    struct dpos pos;
    memset(&pos, 0, sizeof pos);
    uint32_t run_start = 0, off = 0;
    int run = 0;
    for (;;) {
        int r = dir_load(fs, dir->clus, off / fs->csize, &pos);
        if (r < 0) return r;
        if (r == 0) break;                                   /* past the last cluster */
        const uint8_t *e = fs->dbuf + off % fs->csize;
        if (e[0] == 0x00 || e[0] == 0xE5) {
            if (!run) run_start = off;
            if (++run == count) { *out = run_start; return 0; }
        } else run = 0;
        off += 32;
        if (off >= 0x200000) return -E_NOSPC;               /* 65536 entries: FAT's limit */
    }
    /* extend the directory by one zeroed cluster */
    uint32_t last = 0, c = dir->clus, n = 0;
    while (c) { last = c; int r = fat_next(fs, c, &c); if (r < 0) return r; if (++n > fs->nclus) return -E_IO; }
    uint32_t nc;
    int r = alloc_clus(fs, &nc);
    if (r < 0) return r;
    memset(fs->cbuf, 0, fs->csize);
    if ((r = wr_sec(fs, clus_sec(fs, nc), fs->spc, fs->cbuf)) < 0) return r;
    if ((r = fat_set(fs, last, nc)) < 0) return r;
    if ((r = fc_flush(fs)) < 0) return r;
    if (!run) run_start = off;
    *out = run_start;
    return 0;
}

/* Write a name's entries (long-name slots, then the 8.3 entry `ent`, whose name bytes and
 * case flags are filled in here) into dir. Returns the 8.3 entry's offset. */
static int write_name(struct fat_fs *fs, struct node *dir, const char *name, uint8_t ent[32], uint32_t *eoff) {
    uint8_t sfn[11], flags = 0;
    uint16_t u[260];
    int nl = 0, slots = 1;
    int r;
    if (!as_sfn(name, sfn, &flags)) {
        nl = utf8_to_utf16(name, u);
        if (nl < 0) return -E_INVAL;
        if ((r = make_alias(fs, dir, name, sfn)) < 0) return r;
        slots += (nl + 12) / 13;
    }
    memcpy(ent, sfn, 11);
    ent[12] = flags;
    uint32_t start;
    if ((r = find_slots(fs, dir, slots, &start)) < 0) return r;
    uint8_t sum = sfn_checksum(sfn);
    int nlfn = slots - 1;
    for (int i = 0; i < nlfn; i++) {
        int ord = nlfn - i;                                  /* last piece first */
        uint8_t l[32];
        memset(l, 0, 32);
        l[0] = (uint8_t)(ord | (i == 0 ? 0x40 : 0));
        l[11] = ATTR_LFN;
        l[13] = sum;
        static const int pos[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
        for (int k = 0; k < 13; k++) {
            int idx = (ord - 1) * 13 + k;
            uint16_t ch = idx < nl ? u[idx] : idx == nl ? 0x0000 : 0xFFFF;
            wr16(l + pos[k], ch);
        }
        if ((r = write_entry(fs, dir->clus, start + (uint32_t)i * 32, l)) < 0) return r;
    }
    *eoff = start + (uint32_t)nlfn * 32;
    return write_entry(fs, dir->clus, *eoff, ent);
}

static int erase_name(struct fat_fs *fs, uint32_t dclus, uint32_t first, uint32_t eoff) {
    for (uint32_t o = first; o <= eoff; o += 32) {
        uint8_t e[32];
        int r = read_entry(fs, dclus, o, e);
        if (r < 0) return r;
        e[0] = 0xE5;
        if ((r = write_entry(fs, dclus, o, e)) < 0) return r;
    }
    return 0;
}

/* ---- operations ------------------------------------------------------------------------------- */
static int get_dir(struct fat_fs *fs, uint64_t ino, struct node **out) {
    struct node *n = node_get(fs, ino);
    if (!n) return -E_NOENT;
    if (!(n->attr & ATTR_DIR)) return -E_NOTDIR;
    *out = n;
    return 0;
}

int fat_lookup(struct fat_fs *fs, uint64_t dir, const char *name, uint64_t *ino) {
    struct node *d;
    int r = get_dir(fs, dir, &d);
    if (r < 0) return r;
    if (!strcmp(name, ".")) { *ino = d->ino; return 0; }
    if (!strcmp(name, "..")) { *ino = d->parent; return 0; }
    struct dent e;
    r = dir_find(fs, d, name, &e);
    if (r < 0) return r;
    if (r == 0) return -E_NOENT;
    struct node *n = node_for(fs, d, &e);
    if (!n) return -E_NOMEM;
    *ino = n->ino;
    return 0;
}

int fat_getattr(struct fat_fs *fs, uint64_t ino, struct fat_stat *st) {
    struct node *n = node_get(fs, ino);
    if (!n) return -E_NOENT;
    memset(st, 0, sizeof *st);
    st->ino = ino;
    st->is_dir = (n->attr & ATTR_DIR) != 0;
    st->readonly = (n->attr & ATTR_RO) != 0;
    st->size = n->size;
    if (ino != FAT_ROOT_INO) {
        uint8_t e[32];
        int r = read_entry(fs, n->dclus, n->eoff, e);
        if (r < 0) return r;
        st->mtime_ns = dos_to_ns(rd16(e + 24), rd16(e + 22));
        st->crtime_ns = dos_to_ns(rd16(e + 16), rd16(e + 14)) + (uint64_t)e[13] * 10000000ull;
        st->atime_ns = dos_to_ns(rd16(e + 18), 0);
    }
    uint32_t count = 0;
    for (uint32_t c = n->clus; c && count <= fs->nclus;) {
        count++;
        int r = fat_next(fs, c, &c);
        if (r < 0) return r;
    }
    st->alloc_bytes = (uint64_t)count * fs->csize;
    if (st->is_dir) st->size = st->alloc_bytes;
    return 0;
}

/* Rewrite n's 8.3 entry from the node (size, cluster, attributes) and optionally its mtime. */
static int update_entry(struct fat_fs *fs, struct node *n, int touch) {
    if (n->ino == FAT_ROOT_INO) return 0;
    uint8_t e[32];
    int r = read_entry(fs, n->dclus, n->eoff, e);
    if (r < 0) return r;
    e[11] = n->attr;
    wr16(e + 20, (uint16_t)(n->clus >> 16));
    wr16(e + 26, (uint16_t)n->clus);
    wr32(e + 28, n->attr & ATTR_DIR ? 0 : n->size);
    if (touch) {
        uint16_t d, t;
        ns_to_dos(now_ns(fs), &d, &t);
        wr16(e + 22, t); wr16(e + 24, d); wr16(e + 18, d);
    }
    return write_entry(fs, n->dclus, n->eoff, e);
}

static int create(struct fat_fs *fs, uint64_t dir, const char *name, int is_dir, uint64_t *ino) {
    if (fs->ro) return -E_ROFS;
    struct node *d;
    int r = get_dir(fs, dir, &d);
    if (r < 0) return r;
    if ((r = name_valid(name)) < 0) return r;
    struct dent ex;
    if ((r = dir_find(fs, d, name, &ex)) < 0) return r;
    if (r == 1) return -E_EXIST;
    uint8_t ent[32];
    memset(ent, 0, 32);
    uint16_t dd, tt;
    ns_to_dos(now_ns(fs), &dd, &tt);
    wr16(ent + 14, tt); wr16(ent + 16, dd); wr16(ent + 18, dd); wr16(ent + 22, tt); wr16(ent + 24, dd);
    uint32_t nc = 0;
    if (is_dir) {
        /* the new directory's cluster with "." and ".." comes first (section 6.7) */
        if ((r = alloc_clus(fs, &nc)) < 0) return r;
        memset(fs->cbuf, 0, fs->csize);
        uint8_t *dot = fs->cbuf, *dotdot = fs->cbuf + 32;
        memset(dot, ' ', 11); dot[0] = '.';
        memset(dotdot, ' ', 11); dotdot[0] = '.'; dotdot[1] = '.';
        dot[11] = dotdot[11] = ATTR_DIR;
        uint32_t pc = d->ino == FAT_ROOT_INO ? 0 : d->clus;   /* ".." of a root child is 0 */
        wr16(dot + 20, (uint16_t)(nc >> 16)); wr16(dot + 26, (uint16_t)nc);
        wr16(dotdot + 20, (uint16_t)(pc >> 16)); wr16(dotdot + 26, (uint16_t)pc);
        for (int i = 0; i < 2; i++) { uint8_t *x = fs->cbuf + 32 * i; wr16(x + 14, tt); wr16(x + 16, dd); wr16(x + 22, tt); wr16(x + 24, dd); }
        if ((r = wr_sec(fs, clus_sec(fs, nc), fs->spc, fs->cbuf)) < 0) goto undo;
        if ((r = fc_flush(fs)) < 0) goto undo;
        ent[11] = ATTR_DIR;
        wr16(ent + 20, (uint16_t)(nc >> 16));
        wr16(ent + 26, (uint16_t)nc);
    } else ent[11] = ATTR_ARCH;
    uint32_t eoff;
    uint64_t dino = d->ino;
    if ((r = write_name(fs, d, name, ent, &eoff)) < 0) goto undo;
    d = node_get(fs, dino);
    struct node *n = node_new(fs);
    if (!n) return -E_NOMEM;
    d = node_get(fs, dino);
    n->ino = fs->next_ino++;
    n->parent = dino;
    n->dclus = d->clus;
    n->eoff = eoff;
    n->clus = nc;
    n->size = 0;
    n->attr = ent[11];
    n->live = 1;
    *ino = n->ino;
    return fc_flush(fs);
undo:
    if (nc) { free_chain(fs, nc); fc_flush(fs); }
    return r;
}

int fat_create(struct fat_fs *fs, uint64_t dir, const char *name, uint64_t *ino) { return create(fs, dir, name, 0, ino); }
int fat_mkdir(struct fat_fs *fs, uint64_t dir, const char *name, uint64_t *ino) { return create(fs, dir, name, 1, ino); }

static int dir_empty(struct fat_fs *fs, uint32_t clus) {
    struct dscan s;
    struct dent d;
    memset(&s, 0, sizeof s);
    s.dclus = clus;
    int r;
    while ((r = dscan_next(fs, &s, &d)) == 1) if (!d.is_dot) return 0;
    return r < 0 ? r : 1;
}

static int remove_entry(struct fat_fs *fs, uint64_t dir, const char *name, int want_dir) {
    if (fs->ro) return -E_ROFS;
    struct node *d;
    int r = get_dir(fs, dir, &d);
    if (r < 0) return r;
    if (!strcmp(name, ".") || !strcmp(name, "..")) return -E_INVAL;
    struct dent e;
    if ((r = dir_find(fs, d, name, &e)) < 0) return r;
    if (r == 0) return -E_NOENT;
    int isdir = (e.raw[11] & ATTR_DIR) != 0;
    if (want_dir && !isdir) return -E_NOTDIR;
    if (!want_dir && isdir) return -E_ISDIR;
    struct node *n = node_for(fs, d, &e);
    if (!n) return -E_NOMEM;
    if (n->holds) return -E_BUSY;
    uint32_t clus = n->clus;
    if (isdir && (r = dir_empty(fs, clus)) <= 0) return r < 0 ? r : -E_NOTEMPTY;
    d = node_get(fs, dir);
    if ((r = erase_name(fs, d->clus, e.first, e.eoff)) < 0) return r;   /* name first ... */
    n = node_get(fs, n->ino);
    n->live = 0;
    if ((r = free_chain(fs, clus)) < 0) return r;                      /* ... then the clusters */
    return fc_flush(fs);
}

int fat_unlink(struct fat_fs *fs, uint64_t dir, const char *name) { return remove_entry(fs, dir, name, 0); }
int fat_rmdir(struct fat_fs *fs, uint64_t dir, const char *name) { return remove_entry(fs, dir, name, 1); }

/* Point a moved directory's ".." at its new parent. */
static int fix_dotdot(struct fat_fs *fs, struct node *n, struct node *newparent) {
    if (!(n->attr & ATTR_DIR) || !n->clus) return 0;
    uint8_t e[32];
    int r = read_entry(fs, n->clus, 32, e);
    if (r < 0) return r;
    if (e[0] != '.' || e[1] != '.') return 0;
    uint32_t pc = newparent->ino == FAT_ROOT_INO ? 0 : newparent->clus;
    wr16(e + 20, (uint16_t)(pc >> 16));
    wr16(e + 26, (uint16_t)pc);
    return write_entry(fs, n->clus, 32, e);
}

int fat_rename(struct fat_fs *fs, uint64_t odir, const char *oname, uint64_t ndir, const char *nname) {
    if (fs->ro) return -E_ROFS;
    struct node *od, *nd;
    int r;
    if ((r = get_dir(fs, odir, &od)) < 0 || (r = get_dir(fs, ndir, &nd)) < 0) return r;
    if ((r = name_valid(nname)) < 0) return r;
    struct dent se, te;
    if ((r = dir_find(fs, od, oname, &se)) < 0) return r;
    if (r == 0) return -E_NOENT;
    struct node *s = node_for(fs, od, &se);
    if (!s) return -E_NOMEM;
    uint64_t sino = s->ino;
    nd = node_get(fs, ndir);
    /* a directory may not move into itself */
    for (uint64_t p = ndir; ; ) {
        if (p == sino) return -E_INVAL;
        if (p == FAT_ROOT_INO) break;
        struct node *pn = node_get(fs, p);
        if (!pn) break;
        p = pn->parent;
    }
    if ((r = dir_find(fs, nd, nname, &te)) < 0) return r;
    int target = r == 1 && !(odir == ndir && te.eoff == se.eoff);
    int same_entry = r == 1 && !target;
    if (same_entry && !strcmp(oname, nname)) return 0;
    if (target) {
        struct node *t = node_for(fs, nd, &te);
        if (!t) return -E_NOMEM;
        s = node_get(fs, sino);
        int sdir = (s->attr & ATTR_DIR) != 0, tdir = (t->attr & ATTR_DIR) != 0;
        if (sdir && !tdir) return -E_NOTDIR;
        if (!sdir && tdir) return -E_ISDIR;
        if (t->holds) return -E_BUSY;
        if (tdir && (r = dir_empty(fs, t->clus)) <= 0) return r < 0 ? r : -E_NOTEMPTY;
        /* 1: the target's entry now describes the source's data (one sector write) */
        uint8_t e[32];
        if ((r = read_entry(fs, t->dclus, t->eoff, e)) < 0) return r;
        uint32_t old = t->clus;
        e[11] = s->attr;
        wr16(e + 20, (uint16_t)(s->clus >> 16));
        wr16(e + 26, (uint16_t)s->clus);
        wr32(e + 28, sdir ? 0 : s->size);
        memcpy(e + 13, se.raw + 13, 11);                     /* the source's timestamps */
        memcpy(e + 22, se.raw + 22, 4);
        if ((r = write_entry(fs, t->dclus, t->eoff, e)) < 0) return r;
        if (fs->dev.flush) fs->dev.flush(fs->dev.ctx);       /* order step 1 before step 2 */
        /* 2: the source's name goes away */
        od = node_get(fs, odir);
        if ((r = erase_name(fs, od->clus, se.first, se.eoff)) < 0) return r;
        /* 3: the target's old data is freed */
        t = node_get(fs, t->ino);
        uint32_t tdclus = t->dclus, teoff = t->eoff;
        t->live = 0;
        s = node_get(fs, sino);
        s->dclus = tdclus;
        s->eoff = teoff;
        s->parent = ndir;
        if ((r = free_chain(fs, old)) < 0) return r;
    } else {
        /* 1: a new name for the source's data in the new directory */
        uint8_t ent[32];
        memcpy(ent, se.raw, 32);
        uint32_t eoff;
        nd = node_get(fs, ndir);
        if ((r = write_name(fs, nd, nname, ent, &eoff)) < 0) return r;
        if (fs->dev.flush) fs->dev.flush(fs->dev.ctx);
        /* 2: the old name goes away (for a case-only rename in the same directory the new
         * slots were placed elsewhere, so the old ones can simply be erased) */
        od = node_get(fs, odir);
        if ((r = erase_name(fs, od->clus, se.first, se.eoff)) < 0) return r;
        s = node_get(fs, sino);
        nd = node_get(fs, ndir);
        s->dclus = nd->clus;
        s->eoff = eoff;
        s->parent = ndir;
    }
    s = node_get(fs, sino);
    nd = node_get(fs, ndir);
    if (odir != ndir && (r = fix_dotdot(fs, s, nd)) < 0) return r;
    return fc_flush(fs);
}

int64_t fat_read(struct fat_fs *fs, uint64_t ino, uint64_t off, void *buf, size_t len) {
    struct node *n = node_get(fs, ino);
    if (!n) return -E_NOENT;
    if (n->attr & ATTR_DIR) return -E_ISDIR;
    if (off >= n->size) return 0;
    if (len > n->size - off) len = (size_t)(n->size - off);
    uint8_t *out = buf;
    size_t done = 0;
    while (done < len) {
        uint64_t pos = off + done;
        uint32_t c;
        int r = clus_at(fs, n, n->clus, (uint32_t)(pos / fs->csize), &c);
        if (r < 0) return r;
        if (!c) { F_LOG("fat: file shorter than its size (ino %lu); run fsck.fat\n", (unsigned long)ino); return -E_IO; }
        uint32_t in = (uint32_t)(pos % fs->csize);
        size_t chunk = fs->csize - in < len - done ? fs->csize - in : len - done;
        if (in == 0 && chunk == fs->csize) r = rd_sec(fs, clus_sec(fs, c), fs->spc, out + done);
        else {
            uint32_t s0 = in / fs->bps, s1 = (uint32_t)((in + chunk + fs->bps - 1) / fs->bps);
            r = rd_sec(fs, clus_sec(fs, c) + s0, s1 - s0, fs->cbuf);
            if (r == 0) memcpy(out + done, fs->cbuf + (in - s0 * fs->bps), chunk);
        }
        if (r < 0) return r;
        done += chunk;
    }
    return (int64_t)done;
}

/* Make the chain of n at least `want` clusters long (new clusters are not zeroed). */
static int grow_chain(struct fat_fs *fs, struct node *n, uint32_t want) {
    uint32_t have = 0, last = 0;
    for (uint32_t c = n->clus; c; ) {
        have++;
        last = c;
        if (have >= want) return 0;
        int r = fat_next(fs, c, &c);
        if (r < 0) return r;
        if (have > fs->nclus) return -E_IO;
    }
    uint32_t first_new = 0, prev = last;
    for (; have < want; have++) {
        uint32_t c;
        int r = alloc_clus(fs, &c);
        if (r < 0) {
            /* give back what this call took: the file stays as it was */
            if (first_new) { free_chain(fs, first_new); if (last) fat_set(fs, last, EOC); }
            return r;
        }
        if (prev) fat_set(fs, prev, c);
        if (!first_new) first_new = c;
        prev = c;
    }
    if (!n->clus) n->clus = first_new;
    return 0;
}

static int64_t write_range(struct fat_fs *fs, struct node *n, uint64_t off, const uint8_t *src, size_t len) {
    size_t done = 0;
    while (done < len) {
        uint64_t pos = off + done;
        uint32_t c;
        int r = clus_at(fs, n, n->clus, (uint32_t)(pos / fs->csize), &c);
        if (r < 0) return r;
        if (!c) return -E_IO;
        uint32_t in = (uint32_t)(pos % fs->csize);
        size_t chunk = fs->csize - in < len - done ? fs->csize - in : len - done;
        if (in == 0 && chunk == fs->csize) {
            r = src ? wr_sec(fs, clus_sec(fs, c), fs->spc, src + done) : (memset(fs->cbuf, 0, fs->csize), wr_sec(fs, clus_sec(fs, c), fs->spc, fs->cbuf));
        } else {
            uint32_t s0 = in / fs->bps, s1 = (uint32_t)((in + chunk + fs->bps - 1) / fs->bps);
            r = rd_sec(fs, clus_sec(fs, c) + s0, s1 - s0, fs->cbuf);
            if (r == 0) {
                if (src) memcpy(fs->cbuf + (in - s0 * fs->bps), src + done, chunk);
                else memset(fs->cbuf + (in - s0 * fs->bps), 0, chunk);
                r = wr_sec(fs, clus_sec(fs, c) + s0, s1 - s0, fs->cbuf);
            }
        }
        if (r < 0) return r;
        done += chunk;
    }
    return (int64_t)done;
}

int64_t fat_write(struct fat_fs *fs, uint64_t ino, uint64_t off, const void *buf, size_t len) {
    if (fs->ro) return -E_ROFS;
    struct node *n = node_get(fs, ino);
    if (!n) return -E_NOENT;
    if (n->attr & ATTR_DIR) return -E_ISDIR;
    if (!len) return 0;
    if (off + len > 0xFFFFFFFFull || off + len < off) return -E_FBIG;
    uint64_t end = off + len;
    uint32_t want = (uint32_t)((end + fs->csize - 1) / fs->csize);
    uint32_t oldclus = n->clus;
    int r = grow_chain(fs, n, want);
    if (r < 0) return r;
    if (oldclus != n->clus) { n->cur_clus = 0; n->cur_idx = 0; }
    int64_t w;
    if (off > n->size && (w = write_range(fs, n, n->size, 0, (size_t)(off - n->size))) < 0) return w;  /* zero the gap */
    if ((w = write_range(fs, n, off, buf, len)) < 0) return w;
    if ((r = fc_flush(fs)) < 0) return r;          /* data, then the FAT, then the entry */
    if (end > n->size) n->size = (uint32_t)end;
    n->attr |= ATTR_ARCH;
    if ((r = update_entry(fs, n, 1)) < 0) return r;
    return (int64_t)len;
}

int fat_truncate(struct fat_fs *fs, uint64_t ino, uint64_t size) {
    if (fs->ro) return -E_ROFS;
    struct node *n = node_get(fs, ino);
    if (!n) return -E_NOENT;
    if (n->attr & ATTR_DIR) return -E_ISDIR;
    if (size > 0xFFFFFFFFull) return -E_FBIG;
    int r;
    if (size > n->size) {
        uint32_t want = (uint32_t)((size + fs->csize - 1) / fs->csize);
        if ((r = grow_chain(fs, n, want)) < 0) return r;
        n->cur_clus = 0;
        int64_t w = write_range(fs, n, n->size, 0, (size_t)(size - n->size));
        if (w < 0) return (int)w;
        if ((r = fc_flush(fs)) < 0) return r;
        n->size = (uint32_t)size;
        return update_entry(fs, n, 1);
    }
    uint32_t keep = (uint32_t)((size + fs->csize - 1) / fs->csize);
    uint32_t tail;
    n->cur_clus = 0;
    n->cur_idx = 0;
    if (keep == 0) {
        tail = n->clus;
        n->clus = 0;
    } else {
        uint32_t lastkeep;
        if ((r = clus_at(fs, 0, n->clus, keep - 1, &lastkeep)) < 0) return r;
        if (!lastkeep) return -E_IO;
        if ((r = fat_next(fs, lastkeep, &tail)) < 0) return r;
        if (tail && (r = fat_set(fs, lastkeep, EOC)) < 0) return r;
    }
    n->size = (uint32_t)size;
    if ((r = update_entry(fs, n, 1)) < 0) return r;       /* the entry first, then free */
    if (tail && (r = free_chain(fs, tail)) < 0) return r;
    return fc_flush(fs);
}

int fat_readdir(struct fat_fs *fs, uint64_t dir, uint64_t *cookie, char name[FAT_NAME_MAX + 1],
                uint64_t *ino, int *is_dir) {
    struct node *d;
    int r = get_dir(fs, dir, &d);
    if (r < 0) return r;
    /* cookie: 0 ".", 1 "..", then 2 + byte offset of the next entry to look at */
    if (*cookie == 0) { memcpy(name, ".", 2); *ino = d->ino; *is_dir = 1; *cookie = 1; return 1; }
    if (*cookie == 1) { memcpy(name, "..", 3); *ino = d->parent; *is_dir = 1; *cookie = 2; return 1; }
    struct dscan s;
    memset(&s, 0, sizeof s);
    s.dclus = d->clus;
    s.off = (uint32_t)(*cookie - 2);
    /* restart at a long-name boundary: the cookie always points just past an 8.3 entry */
    struct dent e;
    uint64_t dino = d->ino;
    while ((r = dscan_next(fs, &s, &e)) == 1) {
        *cookie = 2 + s.off;
        if (e.is_dot) continue;
        d = node_get(fs, dino);
        struct node *n = node_for(fs, d, &e);
        if (!n) return -E_NOMEM;
        size_t l = strlen(e.name);
        memcpy(name, e.name, l + 1);
        *ino = n->ino;
        *is_dir = (n->attr & ATTR_DIR) != 0;
        return 1;
    }
    return r;
}

int fat_set_readonly(struct fat_fs *fs, uint64_t ino, int ro) {
    if (fs->ro) return -E_ROFS;
    struct node *n = node_get(fs, ino);
    if (!n) return -E_NOENT;
    if (ino == FAT_ROOT_INO) return 0;
    uint8_t want = (uint8_t)(ro ? n->attr | ATTR_RO : n->attr & ~ATTR_RO);
    if (want == n->attr) return 0;
    n->attr = want;
    return update_entry(fs, n, 0);
}

int fat_set_mtime(struct fat_fs *fs, uint64_t ino, uint64_t mtime_ns) {
    if (fs->ro) return -E_ROFS;
    struct node *n = node_get(fs, ino);
    if (!n) return -E_NOENT;
    if (ino == FAT_ROOT_INO) return 0;
    uint8_t e[32];
    int r = read_entry(fs, n->dclus, n->eoff, e);
    if (r < 0) return r;
    uint16_t d, t;
    ns_to_dos(mtime_ns, &d, &t);
    wr16(e + 22, t);
    wr16(e + 24, d);
    return write_entry(fs, n->dclus, n->eoff, e);
}

int fat_hold(struct fat_fs *fs, uint64_t ino, int delta) {
    for (size_t i = 0; i < fs->nnodes; i++)
        if (fs->nodes[i].ino == ino && (fs->nodes[i].live || fs->nodes[i].holds)) {
            fs->nodes[i].holds += delta;
            if (fs->nodes[i].holds < 0) fs->nodes[i].holds = 0;
            return 0;
        }
    return -E_NOENT;
}
