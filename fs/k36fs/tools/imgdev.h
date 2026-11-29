/* Host block device over an image file, or a region of one: "disk.img@offset:size" lets the
 * tools work on a GPT partition inside a whole-disk image. offset and size accept K/M/G/s
 * (s = 512-byte sectors) suffixes and must be multiples of 4096 bytes. */
#ifndef IMGDEV_H
#define IMGDEV_H
#include <stdint.h>
#include "k36fs.h"

struct imgdev {
    struct kfs_blockdev bd;
    int fd;
    uint64_t offset;   /* bytes */
    int readonly;
};

/* Returns 0 or -1 with a message printed to stderr. size 0 in the spec = to end of file. */
int  imgdev_open(struct imgdev *d, const char *spec, int readonly);
void imgdev_close(struct imgdev *d);
uint64_t host_now_ns(void);
#endif
