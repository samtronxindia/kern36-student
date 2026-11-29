#include <stdio.h>
#include <math.h>
#include <float.h>
typedef struct { float x, y; } vec2;
typedef struct { double re, im; } cplx;
vec2 add2(vec2 a, vec2 b) { vec2 r = {a.x + b.x, a.y + b.y}; return r; }
cplx cmul(cplx a, cplx b) { cplx r = {a.re * b.re - a.im * b.im, a.re * b.im + a.im * b.re}; return r; }
float fsum(int n, float *v) { float s = 0; for (int i = 0; i < n; i++) s += v[i]; return s; }
double poly(double x) { return ((2 * x - 3) * x + 1) * x - 7; }
int main(void) {
    vec2 a = {1.5f, 2.5f}, b = {0.25f, -1.0f};
    vec2 c = add2(a, b);
    printf("%g %g\n", c.x, c.y);
    cplx z = {1, 2}, w = {3, -1};
    cplx p = cmul(z, w);
    printf("%g %g\n", p.re, p.im);
    float v[5] = {0.1f, 0.2f, 0.3f, 0.4f, 0.5f};
    printf("%.7g\n", fsum(5, v));
    printf("%.10g %.10g\n", poly(1.5), poly(-2.25));
    double nan = NAN, inf = INFINITY;
    printf("%d %d %d %d\n", nan == nan, nan != nan, nan < 1, nan >= 1);
    printf("%d %d %d\n", isnan(nan), isinf(-inf), isfinite(1.0));
    printf("%d %d\n", inf > DBL_MAX, -inf < -DBL_MAX);
    printf("%d %d\n", signbit(-0.0), signbit(1.0));
    float f = 16777216.0f;
    printf("%.1f %.1f\n", f + 1.0f, (double)f + 1.0);
    double d = 0.1;
    float ff = (float)d;
    printf("%d %.17g\n", ff == d, (double)ff);
    printf("%g %g %g\n", sqrt(2.0), fabs(-3.5), floor(-2.5));
    double acc = 0;
    for (int i = 1; i <= 100; i++) acc += 1.0 / i;
    printf("%.15f\n", acc);
    int i = 7;
    double q = i / 2, r = i / 2.0;
    printf("%g %g\n", q, r);
    float neg = -a.x;
    printf("%g %g\n", neg, -(-neg));
    printf("%d\n", (int)(3.99f * 2));
    double mx = DBL_MAX;
    printf("%g %g\n", mx, FLT_MAX);
    unsigned long ul = 3000000000UL;
    float fu = ul;
    printf("%.1f\n", fu);
    long double_to_long = (long)-123456789.9;
    printf("%ld\n", double_to_long);
    printf("%g\n", (double)(float)1e-45);
    double t = 1.0;
    t += 2;
    t *= 3.5;
    t -= 0.25;
    t /= 2;
    printf("%g\n", t);
    float fa[3] = {1.0f, 2.0f};
    fa[2] = fa[0] + fa[1] * 2;
    printf("%g\n", fa[2]);
    printf("%d %d\n", 1.0 < 2.0f, 2.5f >= 2.5);
    return 0;
}
