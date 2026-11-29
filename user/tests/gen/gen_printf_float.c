/* Host-only generator (built with the host glibc, never installed): writes printf
 * floating-point cases "format|hex bits of the double|expected output" used by
 * libc_test.c to check libk36c's exact formatting against glibc.
 *   gcc -O2 -o /tmp/gen gen_printf_float.c && /tmp/gen > ../data/printf_float.txt */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>

static uint64_t s = 88172645463325252ull;
static uint64_t rnd(void) { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return s; }

int main(void) {
    const char *fmts[] = { "%f", "%.0f", "%.1f", "%.2f", "%.3f", "%.10f", "%.17f", "%e", "%.0e",
                           "%.3e", "%.15e", "%E", "%g", "%.0g", "%.1g", "%.3g", "%.10g", "%.17g",
                           "%G", "%#g", "%#.0f", "%#.3g", "%12.4f", "%-12.4e]", "%+g", "% f",
                           "%015.3f", "%+010.2e" };
    int nf = sizeof fmts / sizeof fmts[0];
    double special[] = { 0.0, -0.0, 1.0, -1.0, 0.5, 1.5, 2.5, -2.5, 0.125, 0.1, 0.2, 0.3, 1e-5,
                         123456789.0, 1e15, 1e16, 1e17, 1e21, 1e22, 1e23, 1e100, 1e300, 1.7976931348623157e308,
                         2.2250738585072014e-308, 4.9e-324, 3.141592653589793, 2.718281828459045,
                         0.05, 0.15, 0.25, 0.35, 9.5, 99.5, 999.9999, 0.00001234, 1234567.0,
                         0.000123456, 100.0, 1e-4, 9.9999e-5, 0.9999999, 5e-324, 1.0 / 3.0 };
    for (unsigned i = 0; i < sizeof special / sizeof special[0]; i++)
        for (int f = 0; f < nf; f++) {
            uint64_t b; memcpy(&b, &special[i], 8);
            char out[2000]; snprintf(out, sizeof out, fmts[f], special[i]);
            if (strstr(fmts[f], "#") && strstr(out, ".e")) continue; /* glibc quirk, see below */
            printf("%s|%016lx|%s\n", fmts[f], (unsigned long)b, out);
        }
    for (int i = 0; i < 1500; i++) {
        double d;
        uint64_t b = rnd();
        int kind = i % 3;
        if (kind == 0) { memcpy(&d, &b, 8); if (d != d || d - d != 0) continue; }      /* any bit pattern */
        else if (kind == 1) d = (double)(int64_t)(rnd() % 2000000) / 1000.0 - 1000.0;   /* "money" values */
        else d = ((double)(rnd() >> 11) / 9007199254740992.0) * 1e6;                     /* 0..1e6 */
        memcpy(&b, &d, 8);
        const char *f = fmts[rnd() % (uint64_t)nf];
        if (kind == 0 && (f[1] == 'f' || strstr(f, "f")) && (d > 1e30 || d < -1e30)) f = "%e";
        char out[2000]; snprintf(out, sizeof out, f, d);
        /* glibc prints "1.e+03" for printf("%#.3g", 999.9999): with '#' the trailing zeros
         * must stay ("1.00e+03", as musl and libk36c print). Skip that glibc quirk. */
        if (strstr(f, "#") && strstr(out, ".e")) continue;
        printf("%s|%016lx|%s\n", f, (unsigned long)b, out);
    }
    return 0;
}
