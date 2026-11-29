#include <stdio.h>
int fib(int n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }
int main(void) {
    int s = 0;
    for (int i = 0; i < 10; i++) {
        if (i == 3) continue;
        if (i == 8) break;
        s += i;
    }
    printf("for %d\n", s);
    int j = 0;
    while (j < 5) j++;
    do j += 10; while (j < 30);
    printf("while/do %d\n", j);
    for (int k = 0; k < 6; k++) {
        switch (k) {
        case 0: printf("zero "); break;
        case 1:
        case 2: printf("one-two "); /* fall through */
        case 3: printf("three "); break;
        default: printf("default ");
        }
    }
    printf("\n");
    int n = 0;
again:
    n++;
    if (n < 5) goto again;
    printf("goto %d\n", n);
    printf("fib %d\n", fib(20));
    int x = 0;
    for (;;) { if (++x > 100) break; }
    printf("x %d\n", x);
    return 0;
}
