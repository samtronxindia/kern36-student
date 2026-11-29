#include <stdio.h>
#include <string.h>
#include <stdint.h>
union conv { double d; uint64_t u; struct { uint32_t lo, hi; } w; unsigned char b[8]; };
struct packed_flags { unsigned ready : 1, error : 1, code : 6, count : 24; };
union reg { uint32_t raw; struct packed_flags f; };
struct mix { char tag; union { int i; float f; char s[6]; } v; };
struct node { int kind; union { struct { int l, r; } bin; long leaf; } u; };
long eval(struct node *n, struct node *pool) {
    if (n->kind == 0) return n->u.leaf;
    long a = eval(&pool[n->u.bin.l], pool), b = eval(&pool[n->u.bin.r], pool);
    return n->kind == 1 ? a + b : a * b;
}
int main(void) {
    union conv c;
    c.d = 1.0;
    printf("%016llx %08x %08x %d\n", (unsigned long long)c.u, c.w.hi, c.w.lo, c.b[7]);
    union reg r;
    r.raw = 0;
    r.f.ready = 1;
    r.f.code = 42;
    r.f.count = 0xabcdef;
    printf("%08x\n", r.raw);
    r.raw = 0xffffffff;
    printf("%u %u %u %u\n", r.f.ready, r.f.error, r.f.code, r.f.count);
    struct mix m[3];
    memset(m, 0, sizeof m);
    m[0].tag = 'i'; m[0].v.i = -5;
    m[1].tag = 'f'; m[1].v.f = 2.5f;
    m[2].tag = 's'; strcpy(m[2].v.s, "hello");
    for (int i = 0; i < 3; i++) {
        if (m[i].tag == 'i') printf("%d\n", m[i].v.i);
        else if (m[i].tag == 'f') printf("%g\n", m[i].v.f);
        else printf("%s\n", m[i].v.s);
    }
    struct node pool[5] = {{1, .u.bin = {1, 2}}, {0, .u.leaf = 6}, {2, .u.bin = {3, 4}}, {0, .u.leaf = 7}, {0, .u.leaf = 8}};
    printf("%ld %zu\n", eval(&pool[0], pool), sizeof(struct node));
    struct packed_flags pf = {1, 0, 63, 16777215};
    struct packed_flags copy = pf;
    copy.code--;
    printf("%u %u %u %zu\n", copy.ready, copy.code, copy.count, sizeof copy);
    return 0;
}
