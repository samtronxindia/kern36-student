#include <stdio.h>
#include <string.h>
void swap(int *a, int *b) { int t = *a; *a = *b; *b = t; }
int sum(int *p, int n) { int s = 0; for (int i = 0; i < n; i++) s += p[i]; return s; }
int main(void) {
    int x = 1, y = 2;
    swap(&x, &y);
    printf("%d %d\n", x, y);
    int a[10];
    for (int i = 0; i < 10; i++) a[i] = i * i;
    printf("%d %d\n", sum(a, 10), *(a + 3));
    int *p = a, *q = &a[7];
    printf("%ld %d %d\n", (long)(q - p), *q, p[2]);
    p += 3;
    printf("%d %d %d\n", *p++, *p, *--p);
    char s[] = "hello";
    char *c = s;
    while (*c) c++;
    printf("%ld %s\n", (long)(c - s), s + 1);
    int m[3][4];
    for (int i = 0; i < 3; i++) for (int j = 0; j < 4; j++) m[i][j] = i * 10 + j;
    printf("%d %d %d\n", m[2][3], *(*(m + 1) + 2), (int)sizeof m);
    int (*pm)[4] = m;
    printf("%d\n", pm[1][1]);
    void *vp = &x;
    printf("%d\n", *(int *)vp);
    int **pp = &p;
    **pp = 99;
    printf("%d\n", a[3]);
    printf("%d\n", p == &a[3] && p != q && p < q);
    const char *strs[] = {"a", "bb", "ccc"};
    printf("%s %zu\n", strs[2], strlen(strs[1]));
    return 0;
}
