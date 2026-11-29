#include <stdio.h>
struct s { int a; char b[4]; double c; int *p; };
int g = 5;
int garr[5] = {1, 2, 3};
char gs[] = "global";
char *gp = gs + 2;
int *gip = &garr[2];
struct s gst = {1, "ab", 2.5, &g};
struct s gst2 = {.c = 9.5, .a = 7};
int des[10] = {[3] = 3, [7] = 7, 8};
const char *names[] = {"zero", "one", "two"};
static int counter(void) { static int n; return ++n; }
long glong = -1;
unsigned char guc = 255;
double gd = 1.0 / 4;
int gexpr = sizeof(struct s) * 2 + (3 << 2);
int main(void) {
    printf("%d %d %d %d %s %s %d\n", g, garr[0], garr[2], garr[4], gs, gp, *gip);
    printf("%d %s %g %d\n", gst.a, gst.b, gst.c, *gst.p);
    printf("%d %s %g %p\n", gst2.a, gst2.b, gst2.c, (void *)gst2.p);
    for (int i = 0; i < 10; i++) printf("%d ", des[i]);
    printf("\n%s %s\n", names[1], names[2]);
    counter(); counter();
    printf("%d\n", counter());
    printf("%ld %d %g %d\n", glong, guc, gd, gexpr);
    int l[5] = {1, 2};
    struct s ls = {3, "xy", 1.5, &l[1]};
    printf("%d %d %d %s %d\n", l[0], l[1], l[4], ls.b, *ls.p);
    int z[3][2] = {{1, 2}, {3}, 5, 6};
    printf("%d %d %d %d %d %d\n", z[0][0], z[0][1], z[1][0], z[1][1], z[2][0], z[2][1]);
    char cs[8] = "hi";
    printf("%s %d\n", cs, cs[5]);
    struct { int x, y; } pts[] = {{1, 2}, {3, 4}, {5, 6}};
    printf("%zu %d\n", sizeof pts / sizeof pts[0], pts[2].y);
    int *cl = (int[]){10, 20, 30};
    printf("%d\n", cl[1]);
    return 0;
}
