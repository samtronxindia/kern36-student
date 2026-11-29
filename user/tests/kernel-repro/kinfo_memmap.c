/* kernel-repro (fixed): k36_kinfo(K36_KINFO_MEMMAP) must return the firmware memory map.
 * It used to fail with -ENODATA ("memmap" printed No data available). */
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <k36.h>
#include <k36_kinfo.h>

int main(void) {
    char buf[8192];
    long n = k36_kinfo(K36_KINFO_MEMMAP, buf, sizeof buf);
    if (n < 0) { printf("k36_kinfo(MEMMAP) failed: %s -- FAIL\n", strerror(errno)); return 1; }
    printf("k36_kinfo(MEMMAP) returned %ld bytes -- ok\n%s", n, buf);
    return 0;
}
