#include <stdio.h>
enum color { RED, GREEN = 5, BLUE, LAST = BLUE * 2 };
typedef enum { A = -1, B, C } abc;
typedef unsigned long ulong;
typedef struct node { int v; struct node *next; } node_t;
typedef int arr3[3];
typedef int (*fnp)(int);
static int inc(int x) { return x + 1; }
int main(void) {
    enum color c = BLUE;
    printf("%d %d %d %d\n", RED, GREEN, c, LAST);
    abc x = A;
    printf("%d %d\n", x, C);
    ulong u = 5;
    printf("%lu %zu\n", u, sizeof(ulong));
    node_t n2 = {2, 0}, n1 = {1, &n2};
    printf("%d %d\n", n1.v, n1.next->v);
    arr3 a = {1, 2, 3};
    printf("%zu %d\n", sizeof(arr3), a[2]);
    fnp f = inc;
    printf("%d\n", f(41));
    enum color e2 = 100;
    printf("%d\n", e2);
    enum { NEG = -5 } ne = NEG;
    printf("%d %d\n", ne, ne < 0);
    enum color uc = RED;
    printf("%d\n", uc - 1 < 0);
    printf("%zu\n", sizeof(enum color));
    return 0;
}
