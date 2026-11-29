#include <stdio.h>
#include <string.h>
#if __has_include(<stdio.h>) && !__has_include("no-such-header.h")
#define HAS_INCLUDE_OK 1
#endif
#define MAX(a, b) ({ typeof(a) _a = (a); typeof(b) _b = (b); _a > _b ? _a : _b; })
struct zl { int n; int data[0]; };
static int classify(int c) {
    switch (c) {
    case '0' ... '9': return 1;
    case 'a' ... 'z':
    case 'A' ... 'Z': return 2;
    default: return 0;
    }
}
int $dollar = 7;
int main(void) {
    int i = 3;
    int mx = MAX(i++, 2);
    printf("%d %d\n", mx, i);
    typeof(i) j = 10;
    typeof(int *) p = &j;
    __typeof__(1.5) d = 2.25;
    printf("%d %g %zu\n", *p, d, sizeof(typeof(char[7])));
    int v = ({ int t = 5; t * t; });
    printf("%d\n", v);
    printf("%d %d %d %d\n", classify('5'), classify('q'), classify('Q'), classify('#'));
    int arr[8] = {[0 ... 3] = 1, [6 ... 7] = 2};
    for (int k = 0; k < 8; k++) printf("%d", arr[k]);
    printf("\n%zu %d %d\n", sizeof(struct zl), $dollar, HAS_INCLUDE_OK);
    void *vp = arr;
    vp = (char *)vp + 4;
    printf("%d\n", *(int *)vp);
    __extension__ long long ll = 1LL << 40;
    printf("%lld\n", ll);
    _Static_assert(sizeof(int) == 4, "int is 4 bytes");
    _Alignas(16) char buf[3];
    printf("%d\n", ((unsigned long)buf & 15) == 0);
    printf("%s\n", __func__);
    struct { int a; union { int b; float f; }; struct { short c, d; }; } anon = {1, {2}, {3, 4}};
    printf("%d %d %d %d\n", anon.a, anon.b, anon.c, anon.d);
    unsigned char bytes[4];
    unsigned x = 0x11223344;
    __builtin_memcpy(bytes, &x, 4);
    printf("%x %zu\n", bytes[0], __builtin_strlen("abcd"));
    return 0;
}
