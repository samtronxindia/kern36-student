#include <stdio.h>
#include <string.h>
static long deep(int n) {
    char buf[1000];
    memset(buf, n & 0x7f, sizeof buf);
    if (n == 0) return buf[999];
    return buf[n % 1000] + deep(n - 1);
}
int main(void) {
    int big[50000];
    for (int i = 0; i < 50000; i++) big[i] = i;
    long s = 0;
    for (int i = 0; i < 50000; i++) s += big[i];
    printf("%ld\n", s);
    printf("%ld\n", deep(500));
    double locals[300];
    for (int i = 0; i < 300; i++) locals[i] = i * 0.5;
    double t = 0;
    for (int i = 0; i < 300; i++) t += locals[i];
    printf("%g\n", t);
    struct { char c[100000]; } huge;
    huge.c[99999] = 'z';
    printf("%c\n", huge.c[99999]);
    return 0;
}
