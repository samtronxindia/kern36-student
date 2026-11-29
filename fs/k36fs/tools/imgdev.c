#define _GNU_SOURCE
#include "imgdev.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int d_read(void *ctx, uint64_t blk, uint32_t count, void *buf) {
    struct imgdev *d = ctx;
    size_t len = (size_t)count * 4096;
    off_t off = (off_t)(d->offset + blk * 4096);
    uint8_t *p = buf;
    while (len) {
        ssize_t n = pread(d->fd, p, len, off);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return -1;
        if (n == 0) { memset(p, 0, len); break; }   /* sparse tail of a short file */
        p += n; len -= (size_t)n; off += n;
    }
    return 0;
}

static int d_write(void *ctx, uint64_t blk, uint32_t count, const void *buf) {
    struct imgdev *d = ctx;
    if (d->readonly) return -1;
    size_t len = (size_t)count * 4096;
    off_t off = (off_t)(d->offset + blk * 4096);
    const uint8_t *p = buf;
    while (len) {
        ssize_t n = pwrite(d->fd, p, len, off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n; len -= (size_t)n; off += n;
    }
    return 0;
}

static int d_flush(void *ctx) {
    struct imgdev *d = ctx;
    if (d->readonly) return 0;
    return fdatasync(d->fd) == 0 ? 0 : -1;
}

static int parse_size(const char *s, uint64_t *out) {
    char *end;
    errno = 0;
    unsigned long long v = strtoull(s, &end, 0);
    if (errno || end == s) return -1;
    switch (*end) {
    case 0: break;
    case 's': v *= 512; end++; break;
    case 'K': case 'k': v <<= 10; end++; break;
    case 'M': case 'm': v <<= 20; end++; break;
    case 'G': case 'g': v <<= 30; end++; break;
    default: return -1;
    }
    if (*end) return -1;
    *out = v;
    return 0;
}

int imgdev_open(struct imgdev *d, const char *spec, int readonly) {
    memset(d, 0, sizeof(*d));
    char path[4096];
    uint64_t off = 0, size = 0;
    const char *at = strrchr(spec, '@');
    if (at) {
        size_t n = (size_t)(at - spec);
        if (n >= sizeof path) return -1;
        memcpy(path, spec, n);
        path[n] = 0;
        char tmp[128];
        snprintf(tmp, sizeof tmp, "%s", at + 1);
        char *colon = strchr(tmp, ':');
        if (colon) *colon = 0;
        if (parse_size(tmp, &off) < 0 || (colon && parse_size(colon + 1, &size) < 0)) {
            fprintf(stderr, "bad region in '%s' (want IMAGE@offset:size)\n", spec);
            return -1;
        }
    } else {
        snprintf(path, sizeof path, "%s", spec);
    }
    if (off % 4096 || size % 4096) {
        fprintf(stderr, "offset and size must be multiples of 4096 bytes\n");
        return -1;
    }
    d->fd = open(path, readonly ? O_RDONLY : O_RDWR);
    if (d->fd < 0) { fprintf(stderr, "%s: %s\n", path, strerror(errno)); return -1; }
    struct stat st;
    if (fstat(d->fd, &st) < 0) { close(d->fd); return -1; }
    uint64_t fsize = (uint64_t)st.st_size;
    if (S_ISBLK(st.st_mode)) {
        off_t e = lseek(d->fd, 0, SEEK_END);
        fsize = e < 0 ? 0 : (uint64_t)e;
    }
    if (!size) size = fsize > off ? fsize - off : 0;
    if (off + size > fsize) {
        fprintf(stderr, "%s: region %llu+%llu is beyond the end of the file (%llu bytes)\n", path,
                (unsigned long long)off, (unsigned long long)size, (unsigned long long)fsize);
        close(d->fd);
        return -1;
    }
    d->offset = off;
    d->readonly = readonly;
    d->bd.ctx = d;
    d->bd.block_count = size / 4096;
    d->bd.read = d_read;
    d->bd.write = d_write;
    d->bd.flush = d_flush;
    return 0;
}

void imgdev_close(struct imgdev *d) {
    if (d->fd >= 0) close(d->fd);
    d->fd = -1;
}

uint64_t host_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
