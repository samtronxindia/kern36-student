#include <stdio.h>
#include <stdint.h>
unsigned popcount(uint64_t x) { unsigned c = 0; while (x) { c += x & 1; x >>= 1; } return c; }
uint32_t rotl(uint32_t x, int r) { return (x << r) | (x >> (32 - r)); }
int main(void) {
    printf("%u %u\n", popcount(0xff00ff00ff00ffULL), popcount(-1));
    printf("%08x\n", rotl(0x12345678, 8));
    int64_t n = -1;
    printf("%lld %llu\n", (long long)(n >> 63), (unsigned long long)((uint64_t)n >> 63));
    int32_t s = -0x40000000;
    printf("%d %d\n", s >> 1, s << 1);
    uint8_t b = 0x81;
    printf("%d %d\n", b << 1, (uint8_t)(b << 1));
    printf("%d\n", 1 << 31 < 0);
    uint64_t one = 1;
    printf("%llx\n", (unsigned long long)(one << 63));
    int sh = 5;
    printf("%d %u %ld\n", 1000 >> sh, 0x80000000u >> sh, -1000L >> sh);
    unsigned x = 0xdeadbeef;
    printf("%x %x %x %x\n", x & 0xffff, x | 0xf, x ^ x, ~x);
    printf("%d\n", (x >> 16) == 0xdead);
    long long ll = 0x123456789LL;
    printf("%llx\n", ll << 4);
    return 0;
}
