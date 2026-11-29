/* k36fs-replay - recover a crashed K36FS image with YOUR journal recovery (lab 7).
 *
 *   k36fs-replay [-v] IMAGE      replay the committed transactions of IMAGE in place
 *
 * -v prints what your code passes to lab7_say(). Exit status 0 on success. */
#include "lab7.h"
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv) {
    int verbose = 0, i = 1;
    if (argc > 1 && !strcmp(argv[1], "-v")) { verbose = 1; i = 2; }
    if (i + 1 != argc) { fprintf(stderr, "usage: k36fs-replay [-v] IMAGE\n"); return 2; }
    struct lab7_disk d;
    if (lab7_open(&d, argv[i]) < 0) return 1;
    d.verbose = verbose;
    int n = lab7_recover(&d);
    lab7_close(&d);
    if (n < 0) { fprintf(stderr, "k36fs-replay: %s: recovery failed (%d)\n", argv[i], n); return 1; }
    printf("k36fs-replay: %s: %d transaction(s) replayed, %llu block write(s), %llu flush(es)\n", argv[i], n,
           (unsigned long long)d.writes, (unsigned long long)d.flushes);
    return 0;
}
