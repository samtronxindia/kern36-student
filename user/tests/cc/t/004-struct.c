#include <stdio.h>
#include <stddef.h>
struct point { int x, y; };
struct rect { struct point a, b; char name[8]; };
struct mixed { char c; int i; char d; long l; short s; };
union u { int i; char c[4]; float f; };
struct point mk(int x, int y) { struct point p = {x, y}; return p; }
int area(struct rect r) { return (r.b.x - r.a.x) * (r.b.y - r.a.y); }
int main(void) {
    struct point p = {1, 2};
    struct rect r = {{0, 0}, {3, 4}, "box"};
    printf("%d %d %d %s\n", p.x, p.y, area(r), r.name);
    struct point q = mk(5, 6);
    printf("%d %d\n", q.x, q.y);
    struct point *pp = &q;
    pp->x = 9;
    printf("%d\n", q.x);
    printf("%zu %zu %zu %zu %zu\n", sizeof(struct mixed), offsetof(struct mixed, i), offsetof(struct mixed, d),
           offsetof(struct mixed, l), offsetof(struct mixed, s));
    union u x;
    x.i = 0x41424344;
    printf("%c%c%c%c %zu\n", x.c[0], x.c[1], x.c[2], x.c[3], sizeof x);
    struct rect r2 = r;
    r2.a.x = -1;
    printf("%d %d\n", r.a.x, r2.a.x);
    struct { int a; struct { int b, c; } in; } anon = {1, {2, 3}};
    printf("%d %d %d\n", anon.a, anon.in.b, anon.in.c);
    struct point arr[3] = {{1, 2}, {3, 4}, {5, 6}};
    int s = 0;
    for (int i = 0; i < 3; i++) s += arr[i].x * arr[i].y;
    printf("%d\n", s);
    return 0;
}
