#include <stdio.h>
double sq(double x) { return x * x; }
float half(float f) { return f / 2; }
double mix(int a, double b, float c, long d) { return a + b + c + d; }
int main(void) {
    double d = 3.5;
    float f = 1.25f;
    printf("%f %f %f\n", d, sq(d), half(f));
    printf("%g %e %.3f\n", d / 3, d * 1e10, -d);
    printf("%f\n", mix(1, 2.5, 3.25f, 4));
    int i = (int)7.9, j = (int)-7.9;
    printf("%d %d\n", i, j);
    double x = 10;
    x /= 4;
    printf("%f %d %d\n", x, x > 2, x < 2);
    unsigned long big = 18446744073709551615UL;
    printf("%.0f\n", (double)big);
    double huge = 1.5e19;
    printf("%lu\n", (unsigned long)huge);
    printf("%d\n", 0.1 + 0.2 == 0.3);
    float g = 0.1f;
    printf("%.10f\n", (double)g);
    printf("%f\n", (float)1 / 3);
    double arr[4] = {1.5, 2.5, 3.5};
    double s = 0;
    for (int k = 0; k < 4; k++) s += arr[k];
    printf("%f\n", s);
    printf("%d %d\n", !0.0, !0.5);
    double n = -0.0;
    printf("%f %d\n", n, n == 0);
    return 0;
}
