/* memhog - grow the heap and touch every page (memory management demo).
 *   memhog [MIB] [STEP_MIB]   allocates MIB mebibytes (default 64) in STEP_MIB chunks
 *   (default 4), writes to every page so it is really backed by memory, checks the data,
 *   and reports progress. Watch "free" in another session, or see what happens when the
 *   machine runs out. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv) {
    long mib = argc > 1 ? atol(argv[1]) : 64, step = argc > 2 ? atol(argv[2]) : 4;
    if (mib < 1 || step < 1) { fprintf(stderr, "usage: memhog [MIB] [STEP_MIB]\n"); return 1; }
    long page = sysconf(_SC_PAGESIZE);
    char **chunks = calloc((size_t)(mib / step + 2), sizeof *chunks);
    long got = 0;
    int n = 0;
    while (got < mib) {
        size_t sz = (size_t)step << 20;
        char *p = malloc(sz);
        if (!p) { printf("memhog: malloc failed after %ld MiB\n", got); break; }
        for (size_t off = 0; off < sz; off += (size_t)page) p[off] = (char)(off / (size_t)page + n);
        chunks[n++] = p;
        got += step;
        printf("memhog: %ld MiB allocated and touched\n", got);
        fflush(stdout);
    }
    long bad = 0;
    for (int i = 0; i < n; i++)
        for (size_t off = 0; off < ((size_t)step << 20); off += (size_t)page)
            if (chunks[i][off] != (char)(off / (size_t)page + i)) bad++;
    printf("memhog: verified %ld MiB, %ld bad pages\n", got, bad);
    for (int i = 0; i < n; i++) free(chunks[i]);
    free(chunks);
    return bad != 0;
}
