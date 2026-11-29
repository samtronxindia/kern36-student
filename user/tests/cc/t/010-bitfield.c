#include <stdio.h>
struct bf { unsigned a : 3; signed b : 4; unsigned c : 9; int d : 1; unsigned long e : 40; _Bool f : 1; };
struct flags { unsigned char x : 1, y : 1, z : 6; };
int main(void) {
    struct bf s = {0};
    s.a = 9;
    s.b = -3;
    s.c = 300;
    s.d = -1;
    s.e = 0x123456789aUL;
    s.f = 5;
    printf("%u %d %u %d %lx %d %zu\n", s.a, s.b, s.c, s.d, (unsigned long)s.e, s.f, sizeof s);
    s.b += 10;
    printf("%d\n", s.b);
    s.a++;
    printf("%u\n", s.a);
    printf("%d\n", s.a - 5 < 0);
    struct flags f = {1, 0, 33};
    printf("%d %d %d %zu\n", f.x, f.y, f.z, sizeof f);
    int r = (s.c = 1023);
    printf("%d %u\n", r, s.c);
    return 0;
}
