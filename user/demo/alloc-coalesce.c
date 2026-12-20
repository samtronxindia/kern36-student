/* alloc-coalesce - freeing merges neighbours: splitting in reverse
 *
 * What it shows: three blocks A, B, C are allocated next to each other (each split off
 * the big free block). A is freed: a hole. C is freed: it merges with the free space
 * after it. Then B is freed: it has free neighbours on BOTH sides and the three become
 * one block again, so the heap looks as before the first malloc. The header and footer
 * of every block (the "boundary tags") are what let free() find both neighbours at once.
 * OSTEP: chapter 17 (splitting and coalescing, the free list, headers).
 * Run it under: mallocwatch /usr/demo/alloc-coalesce     mallocwatch -v /usr/demo/alloc-coalesce
 * Point at: "split" on each malloc; free(A) leaves two free blocks on the list; free(C)
 * "merged with the free block AFTER it"; free(B) "merged with the free blocks on BOTH
 * sides"; fragmentation back to 0%. */
#include <stdio.h>
#include <stdlib.h>

int main(void) {
    char *a = malloc(100), *b = malloc(300), *c = malloc(500);
    free(a);
    free(c);
    free(b);
    printf("alloc-coalesce: A=%p B=%p C=%p allocated and freed; one free block again\n",
           (void *)a, (void *)b, (void *)c);
    return 0;
}
