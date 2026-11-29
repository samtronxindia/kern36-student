#include <stdio.h>
#include <stdlib.h>
int add(int a, int b) { return a + b; }
int mul(int a, int b) { return a * b; }
int apply(int (*f)(int, int), int a, int b) { return f(a, b); }
int cmp(const void *a, const void *b) { return *(const int *)a - *(const int *)b; }
typedef int (*binop)(int, int);
binop pick(int m) { return m ? mul : add; }
struct ops { const char *name; binop fn; } table[] = {{"add", add}, {"mul", mul}};
int main(void) {
    printf("%d %d\n", apply(add, 3, 4), apply(mul, 3, 4));
    printf("%d\n", pick(1)(6, 7));
    for (int i = 0; i < 2; i++) printf("%s %d\n", table[i].name, table[i].fn(5, 5));
    int a[] = {5, 3, 9, 1, 7};
    qsort(a, 5, sizeof a[0], cmp);
    for (int i = 0; i < 5; i++) printf("%d ", a[i]);
    printf("\n");
    int (*fp)(int, int) = &add;
    printf("%d %d\n", (*fp)(1, 2), fp(3, 4));
    binop arr[2] = {add, mul};
    printf("%d\n", arr[1](arr[0](1, 2), 10));
    return 0;
}
