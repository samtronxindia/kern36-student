#include <stdio.h>
#include <stdarg.h>
int sum(int n, ...) {
    va_list ap;
    va_start(ap, n);
    int s = 0;
    for (int i = 0; i < n; i++) s += va_arg(ap, int);
    va_end(ap);
    return s;
}
double dsum(int n, ...) {
    va_list ap;
    va_start(ap, n);
    double s = 0;
    for (int i = 0; i < n; i++) s += va_arg(ap, double);
    va_end(ap);
    return s;
}
void mixed(const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    for (const char *p = fmt; *p; p++) {
        if (*p == 'i') printf("i=%d ", va_arg(ap, int));
        else if (*p == 'd') printf("d=%g ", va_arg(ap, double));
        else if (*p == 's') printf("s=%s ", va_arg(ap, char *));
        else if (*p == 'l') printf("l=%ld ", va_arg(ap, long));
    }
    printf("| first again: %d\n", va_arg(ap2, int));
    va_end(ap2);
    va_end(ap);
}
void myprintf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
}
int main(void) {
    printf("%d\n", sum(5, 1, 2, 3, 4, 5));
    printf("%d\n", sum(10, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10));
    printf("%g\n", dsum(3, 1.5, 2.5, 3.0));
    printf("%g\n", dsum(10, 1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0, 10.0));
    mixed("idsdlidididid", 1, 2.5, "x", 3.5, 99L, 4, 5.5, 6, 7.5, 8, 9.5, 10, 11.5);
    myprintf("%s %d %.2f %c\n", "abc", 42, 3.14159, 'z');
    return 0;
}
