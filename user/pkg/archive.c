/* archive.c - the .k36pkg package archive (format version 1). Uncompressed by design:
 * simple to read with hexdump, and the whole package is protected by the SHA-256 that the
 * signed index lists for it. All integers are little-endian.
 *
 *   header   32 bytes  "K36PKG\r\n"  u32 version(1)  u32 flags(0)  u32 control_len
 *                      u32 n_entries  u64 total_len (the whole file, trailer included)
 *   control  control_len bytes of "Key: value" text (see control.c)
 *   entries  n_entries times:
 *            64 bytes  "K36F"  u8 type  u8 0  u16 path_len  u32 mode  u32 uid  u32 gid
 *                      u32 link_len  u64 size  u8 sha256[32]
 *            path_len bytes  path (absolute, e.g. "/bin/sh"; for scripts: "postinst"/"prerm")
 *            link_len bytes  symlink target
 *            size bytes      file data
 *            type: 'd' directory, 'f' regular file, 'l' symlink, 's' maintainer script
 *            mode: permission bits including set-user-ID/set-group-ID/sticky (07777)
 *   trailer  40 bytes  "K36END\0\0"  u8 sha256[32] of every byte before the trailer
 *
 * Entries are sorted by path (byte order), so a directory always comes before its
 * contents. The reader checks every length against limits and the file size, every path
 * (absolute, normalised), each file's SHA-256 and the trailer. */
#include "pkgcore.h"
#include <sha256.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#define HDR_SIZE 32
#define ENT_SIZE 64
#define TRL_SIZE 40
#define MAX_CONTROL (1u << 20)
#define MAX_SCRIPT (1u << 20)
#define MAX_ENTRIES 1000000u

static void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void put64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static uint32_t get32(const uint8_t *p) { uint32_t v = 0; for (int i = 3; i >= 0; i--) v = v << 8 | p[i]; return v; }
static uint64_t get64(const uint8_t *p) { uint64_t v = 0; for (int i = 7; i >= 0; i--) v = v << 8 | p[i]; return v; }

/* ---- writer ----------------------------------------------------------------------------- */

static int w_write(struct pkg_writer *w, const void *p, size_t n) {
    if (write_all(w->fd, p, n) < 0) { snprintf(w->err, sizeof w->err, "write: %s", strerror(errno)); return -1; }
    return 0;
}

int pkgw_create(struct pkg_writer *w, const char *path, const char *control, uint32_t nentries) {
    memset(w, 0, sizeof *w);
    w->fd = open(path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (w->fd < 0) { snprintf(w->err, sizeof w->err, "%s: %s", path, strerror(errno)); return -1; }
    size_t cl = strlen(control);
    if (cl > MAX_CONTROL) { snprintf(w->err, sizeof w->err, "control text too large"); return -1; }
    uint8_t h[HDR_SIZE];
    memset(h, 0, sizeof h);
    memcpy(h, K36PKG_MAGIC, 8);
    put32(h + 8, K36PKG_VERSION);
    put32(h + 12, 0);
    put32(h + 16, (uint32_t)cl);
    put32(h + 20, nentries);
    put64(h + 24, 0);                       /* patched by pkgw_finish */
    w->nexpect = nentries;
    if (w_write(w, h, sizeof h) < 0 || w_write(w, control, cl) < 0) return -1;
    return 0;
}

static int w_entry(struct pkg_writer *w, char type, const char *path, uint32_t mode, uint32_t uid,
                   uint32_t gid, const char *target, uint64_t size, const uint8_t sha[32]) {
    size_t pl = strlen(path), tl = target ? strlen(target) : 0;
    if (pl == 0 || pl >= PKG_PATH_MAX || tl >= PKG_PATH_MAX) { snprintf(w->err, sizeof w->err, "path too long: %s", path); return -1; }
    uint8_t h[ENT_SIZE];
    memset(h, 0, sizeof h);
    memcpy(h, "K36F", 4);
    h[4] = (uint8_t)type;
    h[6] = (uint8_t)pl; h[7] = (uint8_t)(pl >> 8);
    put32(h + 8, mode);
    put32(h + 12, uid);
    put32(h + 16, gid);
    put32(h + 20, (uint32_t)tl);
    put64(h + 24, size);
    if (sha) memcpy(h + 32, sha, 32);
    if (w_write(w, h, sizeof h) < 0 || w_write(w, path, pl) < 0) return -1;
    if (tl && w_write(w, target, tl) < 0) return -1;
    w->n++;
    return 0;
}

int pkgw_add(struct pkg_writer *w, const struct fentry *e, const char *datafile, const void *data) {
    if (!path_is_clean(e->path)) { snprintf(w->err, sizeof w->err, "bad path '%s'", e->path); return -1; }
    if (e->mode & ~07777u) { snprintf(w->err, sizeof w->err, "%s: bad mode %o", e->path, e->mode); return -1; }
    if (e->type == FT_DIR || e->type == FT_LINK) {
        if (e->type == FT_LINK && (!e->target || !*e->target)) { snprintf(w->err, sizeof w->err, "%s: empty link", e->path); return -1; }
        return w_entry(w, e->type, e->path, e->mode, e->uid, e->gid, e->type == FT_LINK ? e->target : 0, 0, 0);
    }
    if (e->type != FT_FILE) { snprintf(w->err, sizeof w->err, "%s: bad type", e->path); return -1; }
    if (data) {
        uint8_t sha[32];
        sha256(data, e->size, sha);
        if (w_entry(w, 'f', e->path, e->mode, e->uid, e->gid, 0, e->size, sha) < 0) return -1;
        return w_write(w, data, e->size);
    }
    uint8_t sha[32];
    uint64_t size;
    if (sha256_file(datafile, sha, &size) < 0) { snprintf(w->err, sizeof w->err, "%s: %s", datafile, strerror(errno)); return -1; }
    if (w_entry(w, 'f', e->path, e->mode, e->uid, e->gid, 0, size, sha) < 0) return -1;
    int fd = open(datafile, O_RDONLY | O_CLOEXEC);
    if (fd < 0) { snprintf(w->err, sizeof w->err, "%s: %s", datafile, strerror(errno)); return -1; }
    char *b = xmalloc(65536);
    uint64_t left = size;
    while (left) {
        int n = read_full(fd, b, left < 65536 ? (size_t)left : 65536);
        if (n <= 0) { snprintf(w->err, sizeof w->err, "%s: changed while packing", datafile); free(b); close(fd); return -1; }
        if (w_write(w, b, (size_t)n) < 0) { free(b); close(fd); return -1; }
        left -= (uint64_t)n;
    }
    free(b);
    close(fd);
    return 0;
}

int pkgw_script(struct pkg_writer *w, const char *name, const char *text) {
    size_t n = strlen(text);
    if (n > MAX_SCRIPT) { snprintf(w->err, sizeof w->err, "script %s too large", name); return -1; }
    uint8_t sha[32];
    sha256(text, n, sha);
    if (w_entry(w, 's', name, 0755, 0, 0, 0, n, sha) < 0) return -1;
    return w_write(w, text, n);
}

int pkgw_finish(struct pkg_writer *w) {
    if (w->n != w->nexpect) { snprintf(w->err, sizeof w->err, "wrote %u entries, header says %u", w->n, w->nexpect); return -1; }
    off_t end = lseek(w->fd, 0, SEEK_END);
    if (end < 0) { snprintf(w->err, sizeof w->err, "lseek: %s", strerror(errno)); return -1; }
    uint8_t t[8];
    put64(t, (uint64_t)end + TRL_SIZE);
    if (pwrite(w->fd, t, 8, 24) != 8) { snprintf(w->err, sizeof w->err, "pwrite: %s", strerror(errno)); return -1; }
    /* hash everything written so far */
    struct sha256 c;
    sha256_init(&c);
    char *b = xmalloc(65536);
    off_t off = 0;
    while (off < end) {
        ssize_t n = pread(w->fd, b, (size_t)(end - off < 65536 ? end - off : 65536), off);
        if (n <= 0) { free(b); snprintf(w->err, sizeof w->err, "pread failed"); return -1; }
        sha256_update(&c, b, (size_t)n);
        off += n;
    }
    free(b);
    uint8_t trl[TRL_SIZE];
    memset(trl, 0, sizeof trl);
    memcpy(trl, "K36END\0\0", 8);
    sha256_final(&c, trl + 8);
    if (lseek(w->fd, 0, SEEK_END) < 0 || w_write(w, trl, sizeof trl) < 0) return -1;
    if (fsync(w->fd) < 0 && errno != EINVAL) { snprintf(w->err, sizeof w->err, "fsync: %s", strerror(errno)); return -1; }
    close(w->fd);
    w->fd = -1;
    return 0;
}

/* ---- reader ----------------------------------------------------------------------------- */

#define RSHA(r) ((struct sha256 *)(r)->sha)
#define ESHA(r) ((struct sha256 *)(r)->esha)

static int r_read(struct pkg_reader *r, void *p, uint64_t n) {
    if (n > r->total - TRL_SIZE - r->off) { snprintf(r->err, sizeof r->err, "truncated or inconsistent archive"); return -1; }
    int got = read_full(r->fd, p, (size_t)n);
    if (got < 0) { snprintf(r->err, sizeof r->err, "read: %s", strerror(errno)); return -1; }
    if ((uint64_t)got != n) { snprintf(r->err, sizeof r->err, "unexpected end of archive"); return -1; }
    sha256_update(RSHA(r), p, (size_t)n);
    r->off += n;
    return 0;
}

int pkgr_open(struct pkg_reader *r, const char *path) {
    memset(r, 0, sizeof *r);
    r->sha = xmalloc(sizeof(struct sha256));
    r->esha = xmalloc(sizeof(struct sha256));
    sha256_init(RSHA(r));
    r->fd = open(path, O_RDONLY | O_CLOEXEC);
    if (r->fd < 0) { snprintf(r->err, sizeof r->err, "%s: %s", path, strerror(errno)); return -1; }
    struct stat st;
    if (fstat(r->fd, &st) < 0) { snprintf(r->err, sizeof r->err, "%s: %s", path, strerror(errno)); return -1; }
    if (st.st_size < HDR_SIZE + TRL_SIZE) { snprintf(r->err, sizeof r->err, "%s: too small to be a package", path); return -1; }
    r->total = (uint64_t)st.st_size;
    uint8_t h[HDR_SIZE];
    if (r_read(r, h, HDR_SIZE) < 0) return -1;
    if (memcmp(h, K36PKG_MAGIC, 8)) { snprintf(r->err, sizeof r->err, "%s: not a .k36pkg file (bad magic)", path); return -1; }
    if (get32(h + 8) != K36PKG_VERSION) { snprintf(r->err, sizeof r->err, "%s: format version %u not supported", path, get32(h + 8)); return -1; }
    if (get32(h + 12) != 0) { snprintf(r->err, sizeof r->err, "%s: unknown flags %#x (compressed packages are not supported)", path, get32(h + 12)); return -1; }
    uint32_t cl = get32(h + 16);
    r->nentries = get32(h + 20);
    if (get64(h + 24) != r->total) { snprintf(r->err, sizeof r->err, "%s: size %lu does not match the header (%lu): truncated?", path, (unsigned long)r->total, (unsigned long)get64(h + 24)); return -1; }
    if (cl > MAX_CONTROL || r->nentries > MAX_ENTRIES) { snprintf(r->err, sizeof r->err, "%s: header values out of range", path); return -1; }
    r->control = xmalloc(cl + 1);
    if (r_read(r, r->control, cl) < 0) return -1;
    r->control[cl] = 0;
    if (strlen(r->control) != cl) { snprintf(r->err, sizeof r->err, "%s: NUL byte in control text", path); return -1; }
    return 0;
}

static int finish_data(struct pkg_reader *r) {
    char tmp[4096];
    while (r->data_left) {
        ssize_t n = pkgr_read(r, tmp, sizeof tmp);
        if (n < 0) return -1;
    }
    return 0;
}

ssize_t pkgr_read(struct pkg_reader *r, void *buf, size_t n) {
    if (!r->data_left) return 0;
    if (n > r->data_left) n = (size_t)r->data_left;
    if (r_read(r, buf, n) < 0) return -1;
    sha256_update(ESHA(r), buf, n);
    r->data_left -= n;
    if (!r->data_left) {
        uint8_t got[32];
        sha256_final(ESHA(r), got);
        if (memcmp(got, r->want, 32)) { snprintf(r->err, sizeof r->err, "checksum mismatch in archive member"); return -1; }
    }
    return (ssize_t)n;
}

int pkgr_next(struct pkg_reader *r, struct fentry *e) {
    memset(e, 0, sizeof *e);
again:
    if (r->data_left && finish_data(r) < 0) return -1;
    if (r->done == r->nentries) {
        if (r->off != r->total - TRL_SIZE) { snprintf(r->err, sizeof r->err, "extra data after the last entry"); return -1; }
        uint8_t want[32], trl[TRL_SIZE];
        sha256_final(RSHA(r), want);
        int got = read_full(r->fd, trl, TRL_SIZE);
        if (got != TRL_SIZE || memcmp(trl, "K36END\0\0", 8)) { snprintf(r->err, sizeof r->err, "bad trailer"); return -1; }
        if (memcmp(trl + 8, want, 32)) { snprintf(r->err, sizeof r->err, "archive checksum mismatch (corrupt package)"); return -1; }
        sha256_init(RSHA(r));
        r->done++;                       /* don't check twice */
        return 0;
    }
    if (r->done > r->nentries) return 0;
    uint8_t h[ENT_SIZE];
    if (r_read(r, h, ENT_SIZE) < 0) return -1;
    if (memcmp(h, "K36F", 4) || h[5]) { snprintf(r->err, sizeof r->err, "bad entry header #%u", r->done); return -1; }
    char type = (char)h[4];
    uint32_t pl = (uint32_t)h[6] | (uint32_t)h[7] << 8, tl = get32(h + 20);
    uint64_t size = get64(h + 24);
    if (pl == 0 || pl >= PKG_PATH_MAX || tl >= PKG_PATH_MAX) { snprintf(r->err, sizeof r->err, "entry #%u: bad lengths", r->done); return -1; }
    e->type = type;
    e->mode = get32(h + 8);
    e->uid = get32(h + 12);
    e->gid = get32(h + 16);
    e->size = size;
    memcpy(e->sha256, h + 32, 32);
    e->path = xmalloc(pl + 1);
    if (r_read(r, e->path, pl) < 0) { fentry_free(e); return -1; }
    e->path[pl] = 0;
    if (tl) {
        e->target = xmalloc(tl + 1);
        if (r_read(r, e->target, tl) < 0) { fentry_free(e); return -1; }
        e->target[tl] = 0;
    }
    r->done++;
    int ok = strlen(e->path) == pl && (!e->target || strlen(e->target) == tl) && !(e->mode & ~07777u);
    if (type == 's') ok = ok && size <= MAX_SCRIPT && (!strcmp(e->path, "postinst") || !strcmp(e->path, "prerm")) && !tl;
    else if (type == FT_FILE) ok = ok && !tl && path_is_clean(e->path);
    else if (type == FT_DIR) ok = ok && !tl && !size && path_is_clean(e->path);
    else if (type == FT_LINK) ok = ok && tl && !size && path_is_clean(e->path) && !strchr(e->target, '\n');
    else ok = 0;
    if (!ok) { snprintf(r->err, sizeof r->err, "entry '%s': invalid (type '%c')", e->path, type ? type : '?'); fentry_free(e); return -1; }
    if (size > r->total - TRL_SIZE - r->off) { snprintf(r->err, sizeof r->err, "entry '%s': size beyond the end of the archive", e->path); fentry_free(e); return -1; }
    r->data_left = size;
    memcpy(r->want, e->sha256, 32);
    sha256_init(ESHA(r));
    if (!size) {                          /* an empty file: check its hash now */
        uint8_t got[32];
        sha256_final(ESHA(r), got);
        if (type != FT_DIR && type != FT_LINK && memcmp(got, r->want, 32)) {
            snprintf(r->err, sizeof r->err, "checksum mismatch for '%s'", e->path);
            fentry_free(e);
            return -1;
        }
    }
    if (type == 's') {
        char *text = xmalloc(size + 1);
        size_t got = 0;
        while (got < size) {
            ssize_t n = pkgr_read(r, text + got, (size_t)(size - got));
            if (n < 0) { free(text); fentry_free(e); return -1; }
            got += (size_t)n;
        }
        text[size] = 0;
        if (!strcmp(e->path, "postinst")) { free(r->postinst); r->postinst = text; }
        else { free(r->prerm); r->prerm = text; }
        fentry_free(e);
        goto again;
    }
    return 1;
}

void pkgr_close(struct pkg_reader *r) {
    if (r->fd >= 0) close(r->fd);
    free(r->control);
    free(r->postinst);
    free(r->prerm);
    free(r->sha);
    free(r->esha);
    memset(r, 0, sizeof *r);
    r->fd = -1;
}

int pkg_read_all(const char *path, struct pkginfo *info, char **postinst, char **prerm,
                 char *err, size_t errlen) {
    struct pkg_reader r;
    memset(info, 0, sizeof *info);
    info->source = -1;
    if (pkgr_open(&r, path) < 0) { snprintf(err, errlen, "%s", r.err); pkgr_close(&r); return -1; }
    struct stanza *st = 0;
    size_t ns = 0;
    int line = 0;
    if (stanzas_parse(r.control, &st, &ns, &line) < 0 || ns != 1) {
        snprintf(err, errlen, "%s: bad control text (line %d)", path, line);
        if (ns) stanzas_free(st, ns);
        pkgr_close(&r);
        return -1;
    }
    info->ctl = st[0];
    free(st);
    if (pkginfo_from_ctl(info, err, errlen) < 0) goto fail;
    size_t cap = 0;
    char *last = 0;
    for (;;) {
        struct fentry e;
        int k = pkgr_next(&r, &e);
        if (k < 0) { snprintf(err, errlen, "%s: %s", path, r.err); free(last); goto fail; }
        if (k == 0) break;
        if (last && strcmp(last, e.path) >= 0) {
            snprintf(err, errlen, "%s: entries out of order or duplicated at '%s'", path, e.path);
            fentry_free(&e); free(last); goto fail;
        }
        free(last);
        last = xstrdup(e.path);
        if (info->nfiles == cap) { cap = cap ? cap * 2 : 64; info->files = xrealloc(info->files, cap * sizeof *info->files); }
        e.conffile = sl_has(&info->conffiles, e.path);
        info->files[info->nfiles++] = e;
    }
    free(last);
    for (size_t i = 0; i < info->conffiles.n; i++) {
        int found = 0;
        for (size_t j = 0; j < info->nfiles; j++)
            if (!strcmp(info->files[j].path, info->conffiles.v[i]) && info->files[j].type == FT_FILE) found = 1;
        if (!found) { snprintf(err, errlen, "%s: conffile %s is not a regular file in the package", path, info->conffiles.v[i]); goto fail; }
    }
    if (postinst) { *postinst = r.postinst; r.postinst = 0; }
    if (prerm) { *prerm = r.prerm; r.prerm = 0; }
    pkgr_close(&r);
    return 0;
fail:
    pkgr_close(&r);
    pkginfo_free(info);
    info->source = -1;
    return -1;
}
