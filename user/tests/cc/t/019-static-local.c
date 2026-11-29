#include <stdio.h>
int next_id(void) { static int id = 100; return id++; }
int *counter(void) { static int c[3]; c[0]++; return c; }
static int helper(int x) { return x * 3; }
static int file_static = 9;
int main(void) {
    next_id(); next_id();
    printf("%d\n", next_id());
    counter(); counter();
    printf("%d\n", counter()[0]);
    printf("%d %d\n", helper(4), file_static);
    for (int i = 0; i < 3; i++) {
        static int s = 0;
        int a = 0;
        s++; a++;
        printf("%d %d\n", s, a);
    }
    static const char *msg = "static string";
    printf("%s\n", msg);
    return 0;
}
