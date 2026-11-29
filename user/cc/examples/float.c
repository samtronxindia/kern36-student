/* float.c - floating point: arithmetic, conversions, special values, printf.
 *     cc float.c -o float && ./float */
#include <stdio.h>
#include <math.h>
#include <float.h>

/* Newton's method for the square root */
static double newton_sqrt(double x) {
    double g = x > 1 ? x / 2 : 1;
    for (int i = 0; i < 30; i++) g = (g + x / g) / 2;
    return g;
}

/* integrate f from a to b with Simpson's rule */
static double simpson(double (*f)(double), double a, double b, int n) {
    double h = (b - a) / n, s = f(a) + f(b);
    for (int i = 1; i < n; i++) s += f(a + i * h) * (i % 2 ? 4 : 2);
    return s * h / 3;
}

static double square(double x) { return x * x; }

int main(void) {
    printf("sqrt(2): newton %.15f, library %.15f\n", newton_sqrt(2), sqrt(2.0));
    printf("integral of x^2 on [0,3] = %.10f (exact: 9)\n", simpson(square, 0, 3, 100));

    float f = 0.1f;
    double d = 0.1;
    printf("0.1 as float  = %.20f\n0.1 as double = %.20f\n", f, d);
    printf("0.1 + 0.2 == 0.3 ? %s\n", 0.1 + 0.2 == 0.3 ? "yes" : "no");

    printf("(int)3.99 = %d, (int)-3.99 = %d, floor(-3.5) = %g, round(2.5) = %g\n", (int)3.99, (int)-3.99,
           floor(-3.5), round(2.5));
    double big = 1e308;
    printf("1e308 * 10 = %g, -1/0.0 = %g, 0/0.0 is nan: %d\n", big * 10, -1 / 0.0, isnan(0 / 0.0));
    printf("DBL_EPSILON = %g, FLT_MAX = %g\n", DBL_EPSILON, FLT_MAX);
    printf("%%f %%e %%g of 1234.5678: %f %e %g\n", 1234.5678, 1234.5678, 1234.5678);

    double sum = 0;
    for (int i = 1; i <= 1000000; i++) sum += 1.0 / ((double)i * i);
    printf("sum 1/n^2 = %.12f, pi^2/6 = %.12f\n", sum, M_PI * M_PI / 6);
    return 0;
}
