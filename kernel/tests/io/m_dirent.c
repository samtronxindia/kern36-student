/* musl dirent conformance: opendir/readdir/rewinddir/telldir/seekdir/scandir on kern36. */
#include "m_common.h"
#include <dirent.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

static int count(const char *path, int *dirs, int *chr, int *blk) {
    DIR *d = opendir(path);
    if (!d) return -1;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        n++;
        if (dirs && e->d_type == DT_DIR) (*dirs)++;
        if (chr && e->d_type == DT_CHR) (*chr)++;
        if (blk && e->d_type == DT_BLK) (*blk)++;
    }
    closedir(d);
    return n;
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    int dirs = 0, chr = 0, blk = 0;
    int n = count("/", &dirs, 0, 0);
    CHECK(n >= 5 && dirs >= 4, "musl readdir /");
    n = count("/dev", 0, &chr, &blk);
    CHECK(chr >= 8 && blk >= 1, "musl readdir /dev types");
    mkdir("/iot/md", 0755);
    char p[64];
    for (int i = 0; i < 300; i++) {
        snprintf(p, sizeof p, "/iot/md/file%03d", i);
        close(open(p, O_CREAT | O_WRONLY, 0644));
    }
    CHECK(count("/iot/md", 0, 0, 0) == 302, "musl readdir 300 files + . ..");
    DIR *d = opendir("/iot/md");
    struct dirent *e;
    for (int i = 0; i < 100; i++) e = readdir(d);
    long pos = telldir(d);
    e = readdir(d);
    char name[256];
    snprintf(name, sizeof name, "%s", e ? e->d_name : "");
    for (int i = 0; i < 50; i++) readdir(d);
    seekdir(d, pos);
    e = readdir(d);
    CHECK(e && !strcmp(e->d_name, name), "musl telldir/seekdir");
    rewinddir(d);
    int again = 0;
    while (readdir(d)) again++;
    CHECK(again == 302, "musl rewinddir");
    CHECK(dirfd(d) >= 0, "musl dirfd");
    closedir(d);
    struct dirent **list;
    int k = scandir("/iot/md", &list, 0, alphasort);
    CHECK(k == 302 && !strcmp(list[2]->d_name, "file000") && !strcmp(list[301]->d_name, "file299"),
          "musl scandir + alphasort");
    for (int i = 0; i < k; i++) free(list[i]);
    if (k > 0) free(list);
    for (int i = 0; i < 300; i++) { snprintf(p, sizeof p, "/iot/md/file%03d", i); unlink(p); }
    CHECK(rmdir("/iot/md") == 0, "musl cleanup");
    errno = 0;
    CHECK(opendir("/iot/f2") == NULL && errno == ENOTDIR, "musl opendir on a file: ENOTDIR");
    printf("m_dirent: %d failures\n", fails);
    return fails != 0;
}
