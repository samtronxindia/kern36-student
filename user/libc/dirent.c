/* dirent.c - directory streams over the getdents64 system call.
 * The kernel fills a buffer with variable-length records (struct linux_dirent64); readdir
 * hands them out one at a time and refills the buffer when it is used up. */
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include "internal.h"

struct linux_dirent64 {
    uint64_t d_ino;
    int64_t d_off;
    unsigned short d_reclen;
    unsigned char d_type;
    char d_name[];
};

struct _k36_dir {
    int fd;
    size_t pos, len;
    struct dirent ent;
    char buf[4096] __attribute__((aligned(8)));
};

DIR *fdopendir(int fd) {
    DIR *d = malloc(sizeof *d);
    if (!d) return 0;
    d->fd = fd;
    d->pos = d->len = 0;
    return d;
}

DIR *opendir(const char *path) {
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return 0;
    DIR *d = fdopendir(fd);
    if (!d) close(fd);
    return d;
}

struct dirent *readdir(DIR *d) {
    if (d->pos >= d->len) {
        long n = __sys_ret(__sc3(SYS_getdents64, d->fd, d->buf, sizeof d->buf));
        if (n <= 0) return 0;       /* 0 = end of directory; -1 = error (errno set) */
        d->len = (size_t)n;
        d->pos = 0;
    }
    struct linux_dirent64 *k = (struct linux_dirent64 *)(d->buf + d->pos);
    d->pos += k->d_reclen;
    d->ent.d_ino = k->d_ino;
    d->ent.d_off = k->d_off;
    d->ent.d_reclen = sizeof d->ent;
    d->ent.d_type = k->d_type;
    strlcpy(d->ent.d_name, k->d_name, sizeof d->ent.d_name);
    return &d->ent;
}

int closedir(DIR *d) {
    int r = close(d->fd);
    free(d);
    return r;
}

void rewinddir(DIR *d) {
    lseek(d->fd, 0, SEEK_SET);
    d->pos = d->len = 0;
}

int dirfd(DIR *d) { return d->fd; }

int alphasort(const struct dirent **a, const struct dirent **b) { return strcmp((*a)->d_name, (*b)->d_name); }

int scandir(const char *path, struct dirent ***list, int (*filter)(const struct dirent *),
            int (*cmp)(const struct dirent **, const struct dirent **)) {
    DIR *d = opendir(path);
    if (!d) return -1;
    struct dirent **v = 0, *e;
    size_t n = 0, cap = 0;
    errno = 0;
    while ((e = readdir(d))) {
        if (filter && !filter(e)) continue;
        if (n == cap) {
            cap = cap ? cap * 2 : 32;
            struct dirent **nv = realloc(v, cap * sizeof *nv);
            if (!nv) goto fail;
            v = nv;
        }
        if (!(v[n] = malloc(sizeof *e))) goto fail;
        memcpy(v[n++], e, sizeof *e);
    }
    if (errno) goto fail;
    closedir(d);
    if (cmp) qsort(v, n, sizeof *v, (int (*)(const void *, const void *))cmp);
    *list = v;
    return (int)n;
fail:
    while (n) free(v[--n]);
    free(v);
    closedir(d);
    return -1;
}
