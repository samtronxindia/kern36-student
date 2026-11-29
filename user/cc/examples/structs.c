/* structs.c - structs, unions, bit-fields and enums: layout and use.
 *     cc structs.c -o structs && ./structs */
#include <stdio.h>
#include <stddef.h>
#include <stdint.h>

enum shape_kind { CIRCLE, RECT, TRIANGLE };

struct point { int x, y; };

struct shape {
    enum shape_kind kind;
    struct point origin;
    union {                         /* only one of these is meaningful at a time */
        struct { int r; } circle;
        struct { int w, h; } rect;
        struct { struct point b, c; } tri;
    } u;
};

/* bit-fields: several small values packed into one 32-bit word */
struct flags {
    unsigned read : 1, write : 1, exec : 1;
    unsigned owner : 12;
    signed level : 4;
};

/* a union to look at the bytes of a value */
union bytes {
    uint32_t word;
    unsigned char b[4];
};

static long area2(struct shape s) {     /* twice the area, to stay in integers */
    switch (s.kind) {
    case CIRCLE: return 2 * 314 * s.u.circle.r * s.u.circle.r / 100;
    case RECT: return 2L * s.u.rect.w * s.u.rect.h;
    case TRIANGLE: {
        long ax = s.origin.x, ay = s.origin.y;
        long v = (s.u.tri.b.x - ax) * (s.u.tri.c.y - ay) - (s.u.tri.c.x - ax) * (s.u.tri.b.y - ay);
        return v < 0 ? -v : v;
    }
    }
    return 0;
}

static struct point moved(struct point p, int dx, int dy) {   /* returned by value */
    p.x += dx;
    p.y += dy;
    return p;
}

int main(void) {
    struct shape shapes[] = {
        {CIRCLE, {0, 0}, .u.circle = {10}},
        {RECT, {1, 1}, .u.rect = {4, 5}},
        {TRIANGLE, {0, 0}, .u.tri = {{4, 0}, {0, 3}}},
    };
    static const char *names[] = {"circle", "rect", "triangle"};
    for (size_t i = 0; i < sizeof shapes / sizeof shapes[0]; i++)
        printf("%-8s area ~ %ld.%ld\n", names[shapes[i].kind], area2(shapes[i]) / 2, area2(shapes[i]) % 2 * 5);

    struct point p = moved(shapes[1].origin, 10, -3);
    printf("moved point: (%d, %d)\n", p.x, p.y);

    printf("sizeof(struct shape) = %zu, offsetof(u) = %zu\n", sizeof(struct shape), offsetof(struct shape, u));

    struct flags f = {1, 0, 1, 1234, -3};
    printf("flags: r=%u w=%u x=%u owner=%u level=%d (sizeof %zu)\n", f.read, f.write, f.exec, f.owner, f.level,
           sizeof f);
    f.level = 9;    /* does not fit in a signed 4-bit field: wraps to -7 */
    printf("level after storing 9: %d\n", f.level);

    union bytes ub = {0x11223344};
    printf("0x%08x is stored as %02x %02x %02x %02x (little endian)\n", ub.word, ub.b[0], ub.b[1], ub.b[2], ub.b[3]);
    return 0;
}
