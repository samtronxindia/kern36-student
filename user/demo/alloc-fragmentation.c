/* alloc-fragmentation - plenty free in total, no single piece big enough
 *
 * What it shows: the first heap arena of kern36's malloc is 64 KiB. The demo fills it:
 * 12 blocks of 200 bytes (224-byte blocks: header and footer, rounded to 16), then one
 * large block that leaves only about 2 KiB free at the end. Freeing every other small
 * block makes 6 holes of 224 bytes; they cannot coalesce because their neighbours are in
 * use. Now about 3.3 KiB are free, but the largest piece is about 2 KiB: the
 * fragmentation figure (1 - largest free block / all free memory) jumps to about 40 %.
 * A request for 2500 bytes fits in no piece, so malloc must grow the heap (sbrk) although
 * more than 2500 bytes are free. Freeing everything merges all the pieces again.
 * OSTEP: chapter 17 (external fragmentation, splitting and coalescing, the free list).
 * Run it under: mallocwatch /usr/demo/alloc-fragmentation     mallocwatch -S /usr/demo/alloc-fragmentation
 * Point at: the holes ". . ." between the lettered blocks; the free list of small pieces;
 * the fragmentation percentage; "the heap was too small: sbrk grew it" for malloc(2500);
 * the single free block at the end. */
#include <stdio.h>
#include <stdlib.h>

int main(void) {
    char *b[12];
    for (int i = 0; i < 12; i++) b[i] = malloc(200);
    char *filler = malloc(60784);          /* leaves ~2 KiB at the end of the 64 KiB arena */
    for (int i = 0; i < 12; i += 2) { free(b[i]); b[i] = NULL; }
    char *big = malloc(2500);              /* fits in no free piece: the heap grows */
    printf("alloc-fragmentation: 6 holes of 224 bytes and ~2 KiB at the end were free, "
           "yet malloc(2500) needed more heap: %p\n", (void *)big);
    free(big);
    free(filler);
    for (int i = 1; i < 12; i += 2) free(b[i]);
    return 0;
}
