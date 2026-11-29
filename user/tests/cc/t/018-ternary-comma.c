#include <stdio.h>
int main(void) {
    int a = 5, b = 10;
    int m = a > b ? a : b;
    printf("%d\n", m);
    int x = (a++, b++, a + b);
    printf("%d %d %d\n", x, a, b);
    const char *s = a > 3 ? "big" : "small";
    printf("%s\n", s);
    double d = a ? 1 : 2.5;
    printf("%g\n", d);
    int *p = 0;
    int *q = a ? p : 0;
    printf("%d\n", q == 0);
    int i = 0, j = 0;
    int r = (i++ || j++);
    printf("%d %d %d\n", r, i, j);
    r = (i && j++);
    printf("%d %d %d\n", r, i, j);
    r = 0 && (j = 100);
    printf("%d %d\n", r, j);
    int t = 1 ? 2 ? 3 : 4 : 5;
    printf("%d\n", t);
    long big = a > 0 ? 1 : -1L;
    printf("%ld\n", big);
    unsigned u = 1;
    printf("%d\n", (a > 0 ? -1 : u) > 0);
    return 0;
}
