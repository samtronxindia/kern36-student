#include <stdio.h>
#include <stddef.h>
#include <stdint.h>
struct __attribute__((packed)) hdr { uint8_t op; uint32_t xid; uint16_t secs; uint8_t chaddr[3]; uint64_t big; };
struct pk2 { char c; int i; short s; } __attribute__((packed));
struct mem { char c; int i __attribute__((packed)); };
struct pk2 ident(struct pk2 p) { p.i += 1; return p; }
static const uint32_t folded = __builtin_bswap32(0x11223344);
int main(void) {
    printf("%x %x %lx\n", __builtin_bswap16(0x1234), __builtin_bswap32(0xdeadbeef), (unsigned long)__builtin_bswap64(0x0102030405060708UL));
    printf("%x\n", folded);
    printf("%d %d %d %d\n", __builtin_clz(1), __builtin_clz(0x80000000u), __builtin_ctz(8), __builtin_ctzl(1UL << 40));
    printf("%d %d %d\n", __builtin_popcount(0xff), __builtin_popcountl(~0UL), __builtin_clzl(1));
    volatile unsigned v = 0x00f0;
    printf("%d %d\n", __builtin_clz(v), __builtin_ctz(v));
#ifdef __kcc__
    /* gcc calls libgcc's __popcountdi2 here, which libk36c does not have */
    int pc = __builtin_popcount(v), ref = 0;
    for (unsigned t = v; t; t >>= 1) ref += t & 1;
    printf("popcount %s\n", pc == ref ? "ok" : "wrong");
#else
    printf("popcount ok\n");
#endif
    printf("%zu %zu %zu %zu %zu\n", sizeof(struct hdr), offsetof(struct hdr, xid), offsetof(struct hdr, secs),
           offsetof(struct hdr, chaddr), offsetof(struct hdr, big));
    printf("%zu %zu %zu %zu\n", sizeof(struct pk2), offsetof(struct pk2, s), sizeof(struct mem), _Alignof(struct pk2));
    struct hdr h = {1, 0x12345678, 0x9abc, {1, 2, 3}, 0x1122334455667788UL};
    h.xid += 1;
    printf("%x %x %x %d %lx\n", h.op, (unsigned)h.xid, h.secs, h.chaddr[2], (unsigned long)h.big);
    struct pk2 p = {'a', 1000, 7};
    struct pk2 q = ident(p);
    printf("%c %d %d\n", q.c, q.i, q.s);
    unsigned char raw[sizeof(struct hdr)];
    __builtin_memcpy(raw, &h, sizeof raw);
    printf("%02x %02x %02x\n", raw[0], raw[1], raw[5]);
    printf("%d %d\n", __builtin_expect(5, 1), __builtin_constant_p(3 * 4));
    return 0;
}
