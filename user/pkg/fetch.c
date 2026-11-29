/* fetch.c - repository transports. A source URL is one of
 *     file:///abs/dir   file:/abs/dir   /abs/dir      a directory (e.g. a mounted disk)
 *     http://host[:port]/path                         the HTTP/1.1 client in http.c
 *                                                     (optionally with Basic authentication)
 * fetch_file() downloads BASE/REL into DEST.part and renames it to DEST when complete, so a
 * half-downloaded file never has the final name. Nothing here checks content: callers
 * verify signatures (indexes) and SHA-256 sums (packages) before using a file. */
#include "pkgcore.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <sys/stat.h>

static const char *file_path_of(const char *url) {
    if (!strncmp(url, "file://", 7)) return url + 7;    /* file:///x -> /x */
    if (!strncmp(url, "file:", 5)) return url + 5;
    if (url[0] == '/') return url;
    return 0;
}

static int copy_limited(const char *src, int out, uint64_t maxsize, char *err, size_t errlen) {
    int in = open(src, O_RDONLY | O_CLOEXEC);
    if (in < 0) { snprintf(err, errlen, "%s: %s", src, strerror(errno)); return -1; }
    char *b = xmalloc(65536);
    uint64_t total = 0;
    int r = 0;
    for (;;) {
        ssize_t n = read(in, b, 65536);
        if (n < 0) { if (errno == EINTR) continue; snprintf(err, errlen, "%s: %s", src, strerror(errno)); r = -1; break; }
        if (n == 0) break;
        total += (uint64_t)n;
        if (maxsize && total > maxsize) { snprintf(err, errlen, "%s: larger than the expected %lu bytes", src, (unsigned long)maxsize); r = -1; break; }
        if (write_all(out, b, (size_t)n) < 0) { snprintf(err, errlen, "write: %s", strerror(errno)); r = -1; break; }
    }
    free(b);
    close(in);
    return r;
}

int fetch_file(const char *base, const char *rel, const char *dest, uint64_t maxsize, const char *cred,
               char *err, size_t errlen) {
    char *part = xasprintf("%s.part", dest);
    int fd = open(part, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) { snprintf(err, errlen, "%s: %s", part, strerror(errno)); free(part); return -1; }
    int r;
    const char *fp = file_path_of(base);
    if (fp) {
        char *src = path_join(fp, rel);
        r = copy_limited(src, fd, maxsize, err, errlen);
        free(src);
    } else if (!strncasecmp(base, "http://", 7)) {
        char *url = path_join(base, rel);
        r = http_get(url, fd, maxsize, cred, err, errlen);
        free(url);
    } else {
        snprintf(err, errlen, "%s: unsupported URL scheme (use file:// or http://)", base);
        r = -1;
    }
    if (r == 0 && fsync(fd) < 0 && errno != EINVAL) { snprintf(err, errlen, "fsync: %s", strerror(errno)); r = -1; }
    if (close(fd) < 0 && r == 0) { snprintf(err, errlen, "close: %s", strerror(errno)); r = -1; }
    if (r == 0 && rename(part, dest) < 0) { snprintf(err, errlen, "rename %s: %s", dest, strerror(errno)); r = -1; }
    if (r < 0) unlink(part);
    free(part);
    return r;
}
