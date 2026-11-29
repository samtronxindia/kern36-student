#include <stdio.h>
int x = 1;
static int shadow(int x) { { int x = 100; x++; } return x; }
int main(void) {
    printf("%d\n", x);
    int x = 2;
    {
        int x = 3;
        printf("%d\n", x);
        {
            extern int x;
            printf("%d\n", x);
        }
    }
    printf("%d %d\n", x, shadow(7));
    for (int x = 10; x < 12; x++) printf("loop %d\n", x);
    printf("%d\n", x);
    struct s { int a; } v = {5};
    {
        struct s { double d; } w = {2.5};
        printf("%g\n", w.d);
    }
    struct s u = v;
    printf("%d\n", u.a);
    enum { A = 1 };
    { enum { A = 2 }; printf("%d\n", A); }
    printf("%d\n", A);
    typedef int T;
    { typedef double T; T t = 1.5; printf("%g\n", t); }
    T t2 = 3;
    printf("%d\n", t2);
    int i = 0;
    goto inner;
    {
        int y;
    inner:
        y = 9;
        i = y;
    }
    printf("%d\n", i);
    return 0;
}
