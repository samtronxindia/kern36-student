/* linker features, part 1 (built with gcc -fcommon -fPIC by host.sh): COMMON symbols,
 * weak definitions overridden by strong ones, an undefined weak reference, GOT-relative
 * accesses, constructors in .init_array walked through linker-defined symbols. */
#include <stdio.h>
int shared_counter;                                  /* COMMON (also in common2.c) */
int big_common[1000];                                /* COMMON, larger in common2.c */
__attribute__((weak)) int hook(void) { return 1; }   /* overridden in common2.c */
__attribute__((weak)) int only_weak(void) { return 7; }
extern int maybe_missing(void) __attribute__((weak)); /* never defined: address 0 */
extern int counter2;
int bump(void);
static int ctor_ran;
__attribute__((constructor)) static void ctor(void) { ctor_ran += 10; }
extern void (*__init_array_start[])(void), (*__init_array_end[])(void);
int main(void) {
    for (void (**f)(void) = __init_array_start; f < __init_array_end; f++) (*f)();
    shared_counter = 5;
    bump();
    big_common[999] = 3;
    printf("common %d %d %zu\n", shared_counter, counter2, sizeof big_common);
    printf("weak %d %d %d\n", hook(), only_weak(), maybe_missing ? maybe_missing() : -1);
    printf("ctors %d\n", ctor_ran);
    return 0;
}
