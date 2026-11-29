#include <stdio.h>
int main(void) {
    int a = 7, b = -3;
    unsigned u = 7, v = 3;
    long l = -100000000000L;
    printf("%d %d %d %d %d\n", a + b, a - b, a * b, a / b, a % b);
    printf("%u %u %u %u %u\n", u + v, u - v, u * v, u / v, u % v);
    printf("%ld %ld %ld\n", l / 7, l % 7, l * 3);
    printf("%d %d\n", -7 / 2, -7 % 2);
    printf("%u\n", 0u - 1);
    printf("%d\n", 2147483647 + 0);
    printf("%lu\n", (unsigned long)-1);
    printf("%d %d %d\n", 1 << 4, -16 >> 2, 0x7fffffff >> 30);
    printf("%u\n", 0xffffffffu >> 31);
    printf("%d %d %d\n", 6 & 3, 6 | 3, 6 ^ 3);
    printf("%d %d %d\n", ~0, !0, !5);
    return a + b;
}
