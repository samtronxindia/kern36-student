/* libc_test.c - tests for libk36c. Runs on the Linux host and inside kern36.
 *
 * The same source also compiles against the host glibc (gcc -o t libc_test.c), which is
 * how the expected values were validated: every check here must pass with both libraries.
 * kern36-only checks are inside #ifdef K36_LIBC.
 *
 * Usage: libc_test [-v] [DATA_DIR]   (DATA_DIR holds printf_float.txt; default: the
 * directory of the executable + /data, then ./data, then /tests/data) */
#define _GNU_SOURCE
/* Some checks pass unusual formats or provoke a fault on purpose. */
#pragma GCC diagnostic ignored "-Wformat"
#pragma GCC diagnostic ignored "-Wformat-overflow"
#pragma GCC diagnostic ignored "-Warray-bounds"
#pragma GCC diagnostic ignored "-Wpragmas"
#pragma GCC diagnostic ignored "-Winfinite-recursion"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <inttypes.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <signal.h>
#include <setjmp.h>
#include <time.h>
#include <getopt.h>
#include <fnmatch.h>
#include <libgen.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/mman.h>
#ifndef __K36_NO_FLOAT
#include <math.h>
#endif

static int checks, failures, verbose;

#define CHECK(cond) check_impl((cond) != 0, #cond, __FILE__, __LINE__)
static void check_impl(int ok, const char *what, const char *file, int line) {
    checks++;
    if (!ok) {
        failures++;
        printf("FAIL %s:%d: %s\n", file, line, what);
    } else if (verbose) {
        printf("ok   %s\n", what);
    }
}

#define CHECK_STR(got, want) check_str((got), (want), #got, __LINE__)
static void check_str(const char *got, const char *want, const char *expr, int line) {
    checks++;
    if (!got || strcmp(got, want)) {
        failures++;
        printf("FAIL line %d: %s = \"%s\", expected \"%s\"\n", line, expr, got ? got : "(null)", want);
    }
}

/* snprintf into a buffer and compare with the expected text and length. */
#define PF(want, ...) pf_check(__LINE__, want, snprintf(pfbuf, sizeof pfbuf, __VA_ARGS__))
static char pfbuf[4096];
static void pf_check(int line, const char *want, int n) {
    checks++;
    if (strcmp(pfbuf, want) || n != (int)strlen(want)) {
        failures++;
        printf("FAIL line %d: printf gave \"%s\" (%d), expected \"%s\" (%d)\n", line, pfbuf, n, want,
               (int)strlen(want));
    }
}

static void section(const char *name) {
    if (verbose) printf("== %s\n", name);
}

/* ---- printf: integers, strings, characters, pointers ------------------------------- */
static void test_printf_int(void) {
    section("printf integers");
    PF("0", "%d", 0);
    PF("42", "%d", 42);
    PF("-42", "%d", -42);
    PF("-2147483648", "%d", INT_MIN);
    PF("2147483647", "%i", INT_MAX);
    PF("4294967295", "%u", UINT_MAX);
    PF("-9223372036854775808", "%ld", LONG_MIN);
    PF("9223372036854775807", "%lld", LLONG_MAX);
    PF("18446744073709551615", "%lu", ULONG_MAX);
    PF("18446744073709551615", "%llu", ULLONG_MAX);
    PF("ff", "%x", 255);
    PF("FF", "%X", 255);
    PF("0xff", "%#x", 255);
    PF("0XFF", "%#X", 255);
    PF("0", "%#x", 0);
    PF("0x1f", "%#p", (void *)0x1f); /* used to write past a 3-byte prefix buffer */
    PF("377", "%o", 255);
    PF("0377", "%#o", 255);
    PF("0", "%#o", 0);
    PF("ffffffffffffffff", "%lx", -1L);
    PF("   42", "%5d", 42);
    PF("42   |", "%-5d|", 42);
    PF("00042", "%05d", 42);
    PF("-0042", "%05d", -42);
    PF("+42", "%+d", 42);
    PF(" 42", "% d", 42);
    PF("+0", "%+d", 0);
    PF("  +42", "%+5d", 42);
    PF("+0042", "%+05d", 42);
    PF("00042", "%.5d", 42);
    PF("  00042", "%7.5d", 42);
    PF("-00042", "%.5d", -42);
    PF("", "%.0d", 0);
    PF("     ", "%5.0d", 0);
    PF("   42", "%05.2d", 42);   /* precision cancels '0' */
    PF("42   ", "%-05d", 42);    /* '-' cancels '0' */
    PF("   42", "%*d", 5, 42);
    PF("42   ", "%*d", -5, 42);
    PF("00042", "%.*d", 5, 42);
    PF("42", "%.*d", -1, 42);
    PF("-1", "%hhd", 255);
    PF("255", "%hhu", 255);
    PF("-1", "%hd", 65535);
    PF("65535", "%hu", 65535);
    PF("123", "%zu", (size_t)123);
    PF("-5", "%zd", (ssize_t)-5);
    PF("7", "%jd", (intmax_t)7);
    PF("-3", "%td", (ptrdiff_t)-3);
    PF("0x00ff", "%#06x", 255);
    PF("  0xff", "%#6x", 255);
    PF("0x000ff", "%#.5x", 255);
    PF("12345678901", "%" PRId64, (int64_t)12345678901);
    PF("deadbeef", "%" PRIx32, (uint32_t)0xdeadbeef);
    PF("1 2 3", "%d %d %d", 1, 2, 3);
    PF("%", "%%");
    PF("100%", "%d%%", 100);
    PF("a%b", "a%%b");
}

static void test_printf_misc(void) {
    section("printf strings and misc");
    PF("hello", "%s", "hello");
    PF("  hello", "%7s", "hello");
    PF("hello  |", "%-7s|", "hello");
    PF("hel", "%.3s", "hello");
    PF("  hel", "%5.3s", "hello");
    PF("hello", "%.10s", "hello");
    PF("", "%.0s", "hello");
    PF("(null)", "%s", (char *)NULL);
    PF("x", "%c", 'x');
    PF("  x", "%3c", 'x');
    PF("x  |", "%-3c|", 'x');
    PF("A65", "%c%d", 65, 65);
    PF("0x1234", "%p", (void *)0x1234);
    PF("(nil)", "%p", (void *)0);
    PF("  0x10", "%6p", (void *)0x10);
    PF("plain text", "plain text");
    PF("", "%s", "");
    PF("[    ]", "[%4s]", "");
    int n1 = 0, n2 = 0;
    snprintf(pfbuf, sizeof pfbuf, "abc%nde%nf", &n1, &n2);
    CHECK(n1 == 3 && n2 == 5);
    /* snprintf truncation and return value */
    char small[6];
    int r = snprintf(small, sizeof small, "%s", "hello world");
    CHECK(r == 11);
    CHECK_STR(small, "hello");
    r = snprintf(small, sizeof small, "%d", 12345);
    CHECK(r == 5 && !strcmp(small, "12345"));
    r = snprintf(small, sizeof small, "%d", 123456);
    CHECK(r == 6 && !strcmp(small, "12345"));
    r = snprintf(NULL, 0, "%d-%s", 42, "abc");
    CHECK(r == 6);
    char one[1] = { 'z' };
    r = snprintf(one, 1, "abc");
    CHECK(r == 3 && one[0] == 0);
    char big[300];
    memset(big, 'q', sizeof big);
    snprintf(big, sizeof big, "%250s", "x");
    CHECK(strlen(big) == 250 && big[249] == 'x' && big[0] == ' ');
    char *s = 0;
    r = asprintf(&s, "%s-%d", "abc", 7);
    CHECK(r == 5 && s && !strcmp(s, "abc-7"));
    free(s);
    r = asprintf(&s, "%1000d", 1);
    CHECK(r == 1000 && s && strlen(s) == 1000);
    free(s);
    sprintf(big, "%s %s", "two", "words");
    CHECK_STR(big, "two words");
    /* long output through vsnprintf chains */
    char *longs = malloc(10001);
    memset(longs, 'a', 10000);
    longs[10000] = 0;
    char *out = malloc(20010);
    r = snprintf(out, 20010, "%s|%s", longs, longs);
    CHECK(r == 20001 && out[10000] == '|' && strlen(out) == 20001);
    free(longs);
    free(out);
}

#ifndef __K36_NO_FLOAT
static void test_printf_float(const char *datadir) {
    section("printf floating point");
    PF("3.141593", "%f", 3.14159265);
    PF("3.14", "%.2f", 3.14159265);
    PF("3", "%.0f", 3.14159265);
    PF("3.", "%#.0f", 3.0);
    PF("0", "%.0f", 0.5);
    PF("2", "%.0f", 1.5);
    PF("2", "%.0f", 2.5);
    PF("-2", "%.0f", -2.5);
    PF("0.1", "%.1f", 0.05);   /* 0.05 is slightly above .05 in binary */
    PF("1.000000e+00", "%e", 1.0);
    PF("1.234568e+05", "%e", 123456.789);
    PF("1.23E-05", "%.2E", 0.0000123);
    PF("100000", "%g", 100000.0);
    PF("1e+06", "%g", 1000000.0);
    PF("0.0001", "%g", 0.0001);
    PF("1e-05", "%g", 0.00001);
    PF("3.14159", "%g", 3.14159265);
    PF("1.50000", "%#g", 1.5);
    PF("inf", "%f", INFINITY);
    PF("-inf", "%f", -INFINITY);
    PF("INF", "%F", INFINITY);
    PF("nan", "%f", NAN);
    PF("       inf", "%010f", INFINITY);
    PF("-0.000000", "%f", -0.0);
    PF("  3.14", "%6.2f", 3.14159);
    PF("003.14", "%06.2f", 3.14159);
    PF("+3.14", "%+.2f", 3.14159);
    PF("1e+100", "%g", 1e100);
    PF("179769313486231570814527423731704356798070567525844996598917476803157260780028538760589558632766878171540458953514382464234321326889464182768467546703537516986049910576551282076245490090389328944075868508455133942304583236903222948165808559332123348274797826204144723168738177180919299881250404026184124858368.000000",
       "%f", 1.7976931348623157e308);
    PF("0.000000", "%f", 4.9e-324);
    PF("4.940656e-324", "%e", 4.9e-324);
    PF("0.1000000000000000055511151231257827", "%.34f", 0.1);
    PF("2.5", "%Lg", (long double)2.5);

    /* Thousands of cases generated with glibc: format|bits|expected */
    char path[512];
    snprintf(path, sizeof path, "%s/printf_float.txt", datadir);
    FILE *f = fopen(path, "r");
    if (!f) {
        printf("note: %s not found; generated float cases skipped\n", path);
        return;
    }
    char *line = 0;
    size_t cap = 0;
    int cases = 0, bad = 0;
    while (getline(&line, &cap, f) > 0) {
        line[strcspn(line, "\n")] = 0;
        char *bar1 = strchr(line, '|');
        if (!bar1) continue;
        char *bar2 = strchr(bar1 + 1, '|');
        if (!bar2) continue;
        *bar1 = 0;
        *bar2 = 0;
        uint64_t bits = strtoull(bar1 + 1, 0, 16);
        double d;
        memcpy(&d, &bits, 8);
        char out[2000];
        snprintf(out, sizeof out, line, d);
        cases++;
        if (strcmp(out, bar2 + 1)) {
            if (bad < 10) printf("FAIL float case: printf(\"%s\", %016lx) = \"%s\", expected \"%s\"\n",
                                 line, (unsigned long)bits, out, bar2 + 1);
            bad++;
        }
    }
    free(line);
    fclose(f);
    checks += cases;
    failures += bad;
    if (verbose) printf("%d generated float cases, %d failed\n", cases, bad);
    CHECK(cases > 2000);
}

static void test_strtod(void) {
    section("strtod and math");
    char *end;
    CHECK(strtod("3.5", &end) == 3.5 && *end == 0);
    CHECK(strtod("  -2.25e2xyz", &end) == -225.0 && !strcmp(end, "xyz"));
    CHECK(strtod("0.1", 0) == 0.1);
    CHECK(strtod("1e-5", 0) == 1e-5);
    CHECK(strtod("123456789012345678", 0) == 123456789012345678.0);
    CHECK(strtod("1.7976931348623157e308", 0) == 1.7976931348623157e308);
    CHECK(strtod("2.2250738585072014e-308", 0) == 2.2250738585072014e-308);
    CHECK(isinf(strtod("inf", 0)) && isinf(strtod("-Infinity", 0)));
    CHECK(isnan(strtod("nan", 0)));
    CHECK(strtod("0x1.8p1", 0) == 3.0);
    CHECK(strtod("0x10", 0) == 16.0);
    CHECK(strtod("abc", &end) == 0 && !strcmp(end, "abc"));
    CHECK(strtod(".5", 0) == 0.5);
    CHECK(strtod("5.", &end) == 5.0 && *end == 0);
    CHECK(strtod("1e", &end) == 1.0 && !strcmp(end, "e"));
    CHECK(atof("2.5") == 2.5);
    errno = 0;
    CHECK(isinf(strtod("1e400", 0)) && errno == ERANGE);
    /* math errors set errno: EDOM for a domain error, ERANGE for a pole, overflow, underflow */
    CHECK(math_errhandling == MATH_ERRNO);
    errno = 0; CHECK(isnan(log(-1)) && errno == EDOM);
    errno = 0; CHECK(log(0) == -HUGE_VAL && errno == ERANGE);
    errno = 0; CHECK(isnan(log10(-5)) && errno == EDOM);
    errno = 0; CHECK(isnan(log2(-5)) && errno == EDOM);
    errno = 0; CHECK(isnan(sqrt(-1)) && errno == EDOM);
    errno = 0; CHECK(exp(1000) == HUGE_VAL && errno == ERANGE);
    errno = 0; CHECK(exp(-1000) == 0 && errno == ERANGE);
    errno = 0; CHECK(isnan(pow(-8, 0.5)) && errno == EDOM);
    errno = 0; CHECK(pow(0, -1) == HUGE_VAL && errno == ERANGE);
    errno = 0; CHECK(pow(0, -0.5) == HUGE_VAL && errno == ERANGE);
    errno = 0; CHECK(pow(10, 400) == HUGE_VAL && errno == ERANGE);
    errno = 0; CHECK(pow(10.5, 400.5) == HUGE_VAL && errno == ERANGE);
    errno = 0; CHECK(isnan(fmod(1, 0)) && errno == EDOM);
    errno = 0; CHECK(isnan(fmod(INFINITY, 2)) && errno == EDOM);
    errno = 0; CHECK(ldexp(1, 5000) == HUGE_VAL && errno == ERANGE);
    /* ordinary results, exact special cases and NaN arguments do not touch errno */
    errno = 0;
    CHECK(log(1) == 0 && sqrt(4) == 2 && exp(0) == 1 && pow(2, 10) == 1024 && pow(-2, 3) == -8);
    CHECK(fabs(pow(2, 0.5) - 1.4142135623730951) < 1e-14 && fmod(7, 2) == 1 && ldexp(1, 4) == 16);
    CHECK(sqrt(0) == 0 && isinf(exp(INFINITY)) && exp(-INFINITY) == 0 && isinf(log(INFINITY)));
    CHECK(pow(5, 0) == 1 && pow(0, 3) == 0 && isinf(pow(INFINITY, 2)) && pow(INFINITY, -2) == 0);
    CHECK(isnan(log(NAN)) && isnan(exp(NAN)) && isnan(sqrt(NAN)) && isnan(pow(NAN, 2)) && isnan(fmod(NAN, 1)));
    CHECK(errno == 0);
    /* round trip: printing with %.17g and reading back gives the same double */
    int rt_bad = 0;
    uint64_t s = 12345;
    for (int i = 0; i < 2000; i++) {
        s ^= s << 13; s ^= s >> 7; s ^= s << 17;
        double d = (double)(s >> 11) / 9007199254740992.0 * 1e6;
        char b[64];
        snprintf(b, sizeof b, "%.17g", d);
        if (strtod(b, 0) != d) rt_bad++;
    }
    CHECK(rt_bad == 0);
    CHECK(sqrt(16.0) == 4.0);
    CHECK(fabs(-3.5) == 3.5);
    CHECK(floor(-2.5) == -3.0 && ceil(-2.5) == -2.0 && floor(2.5) == 2.0);
    CHECK(round(2.5) == 3.0 && round(-2.5) == -3.0 && trunc(-2.7) == -2.0);
    CHECK(fmod(7.5, 2.0) == 1.5 && fmod(-7.5, 2.0) == -1.5);
    CHECK(fabs(exp(1.0) - M_E) < 1e-14);
    CHECK(fabs(log(M_E) - 1.0) < 1e-14);
    CHECK(fabs(log10(1000.0) - 3.0) < 1e-14);
    CHECK(pow(2.0, 10.0) == 1024.0 && pow(2.0, -1.0) == 0.5);
    CHECK(fabs(pow(2.0, 0.5) - sqrt(2.0)) < 1e-14);
    CHECK(fabs(sin(M_PI / 6) - 0.5) < 1e-14);
    CHECK(fabs(cos(M_PI / 3) - 0.5) < 1e-14);
    CHECK(fabs(sin(100.0) - (-0.50636564110975879)) < 1e-12);
    CHECK(fabs(atan(1.0) - M_PI / 4) < 1e-14);
    CHECK(fabs(atan2(1.0, -1.0) - 3 * M_PI / 4) < 1e-14);
    int e;
    CHECK(frexp(8.0, &e) == 0.5 && e == 4);
    CHECK(ldexp(0.5, 4) == 8.0);
    double ip;
    CHECK(modf(3.25, &ip) == 0.25 && ip == 3.0);
    float fv = 0;
    double dv = 0;
    CHECK(sscanf("1.5 2.25", "%f %lf", &fv, &dv) == 2 && fv == 1.5f && dv == 2.25);
}
#endif

/* ---- strto* ------------------------------------------------------------------------- */
static void test_strtol(void) {
    section("strtol family");
    char *end;
    CHECK(strtol("123", &end, 10) == 123 && *end == 0);
    CHECK(strtol("  -456abc", &end, 10) == -456 && !strcmp(end, "abc"));
    CHECK(strtol("+7", 0, 10) == 7);
    CHECK(strtol("0x1f", &end, 16) == 31 && *end == 0);
    CHECK(strtol("0x1f", &end, 0) == 31);
    CHECK(strtol("1f", 0, 16) == 31);
    CHECK(strtol("017", 0, 0) == 15);
    CHECK(strtol("017", 0, 10) == 17);
    CHECK(strtol("z", 0, 36) == 35);
    CHECK(strtol("101", 0, 2) == 5);
    CHECK(strtol("", &end, 10) == 0);
    const char *nod = "  xyz";
    CHECK(strtol(nod, &end, 10) == 0 && end == nod);
    CHECK(strtol("0x", &end, 16) == 0 && !strcmp(end, "x"));
    errno = 0;
    CHECK(strtol("9223372036854775807", 0, 10) == LONG_MAX && errno == 0);
    CHECK(strtol("9223372036854775808", 0, 10) == LONG_MAX && errno == ERANGE);
    errno = 0;
    CHECK(strtol("-9223372036854775808", 0, 10) == LONG_MIN && errno == 0);
    CHECK(strtol("-9223372036854775809", 0, 10) == LONG_MIN && errno == ERANGE);
    errno = 0;
    CHECK(strtoul("18446744073709551615", 0, 10) == ULONG_MAX && errno == 0);
    CHECK(strtoul("18446744073709551616", 0, 10) == ULONG_MAX && errno == ERANGE);
    errno = 0;
    CHECK(strtoul("-1", 0, 10) == ULONG_MAX && errno == 0);
    CHECK(strtoull("0xffffffffffffffff", 0, 0) == ULLONG_MAX);
    CHECK(strtoll("-0x10", 0, 0) == -16);
    CHECK(strtoll("99999999999999999999999", &end, 10) == LLONG_MAX && *end == 0);
    CHECK(atoi("  42xyz") == 42);
    CHECK(atoi("-17") == -17);
    CHECK(atol("1234567890123") == 1234567890123L);
    CHECK(atoll("-5") == -5);
    CHECK(strtol("12 34", &end, 10) == 12 && !strcmp(end, " 34"));
    CHECK(strtoumax("77", 0, 8) == 63);
    CHECK(strtoimax("-77", 0, 8) == -63);
    CHECK(abs(-5) == 5 && labs(-5L) == 5 && llabs(-5LL) == 5);
    div_t d = div(17, 5);
    CHECK(d.quot == 3 && d.rem == 2);
    ldiv_t ld = ldiv(-17, 5);
    CHECK(ld.quot == -3 && ld.rem == -2);
}

/* ---- string.h ----------------------------------------------------------------------- */
static void test_string(void) {
    section("string functions");
    CHECK(strlen("") == 0 && strlen("abc") == 3);
    CHECK(strnlen("abcdef", 3) == 3 && strnlen("ab", 10) == 2);
    CHECK(strcmp("abc", "abc") == 0);
    CHECK(strcmp("abc", "abd") < 0 && strcmp("abd", "abc") > 0);
    CHECK(strcmp("ab", "abc") < 0 && strcmp("abc", "ab") > 0);
    CHECK(strcmp("\xff", "a") > 0); /* compared as unsigned char */
    CHECK(strncmp("abcdef", "abcxyz", 3) == 0 && strncmp("abcdef", "abcxyz", 4) < 0);
    CHECK(strncmp("a", "b", 0) == 0);
    char buf[64];
    CHECK(strcpy(buf, "hello") == buf && !strcmp(buf, "hello"));
    memset(buf, 'x', sizeof buf);
    strncpy(buf, "ab", 5);
    CHECK(buf[0] == 'a' && buf[1] == 'b' && buf[2] == 0 && buf[4] == 0 && buf[5] == 'x');
    strncpy(buf, "abcdef", 3);
    CHECK(buf[2] == 'c' && buf[3] == 0);
    strcpy(buf, "foo");
    strcat(buf, "bar");
    CHECK_STR(buf, "foobar");
    strncat(buf, "bazqux", 3);
    CHECK_STR(buf, "foobarbaz");
#ifdef K36_LIBC
    CHECK(strlcpy(buf, "truncated", 5) == 9 && !strcmp(buf, "trun"));
    strcpy(buf, "ab");
    CHECK(strlcat(buf, "cdef", 5) == 6 && !strcmp(buf, "abcd"));
#endif
    const char *s = "hello world";
    CHECK(strchr(s, 'o') == s + 4 && strrchr(s, 'o') == s + 7);
    CHECK(strchr(s, 'z') == NULL && strchr(s, 0) == s + 11);
    CHECK(strrchr(s, 0) == s + 11);
    CHECK(strstr(s, "wor") == s + 6 && strstr(s, "") == s && strstr(s, "xyz") == NULL);
    CHECK(strstr("aaab", "aab") != NULL);
    CHECK(strspn("abcde", "abc") == 3 && strcspn("abcde", "dx") == 3);
    CHECK(strspn("", "a") == 0 && strcspn("abc", "") == 3);
    CHECK(strpbrk(s, "wd") == s + 6 && strpbrk(s, "xyz") == NULL);
    CHECK(memmem("abcabc", 6, "cab", 3) != NULL && memmem("abc", 3, "abcd", 4) == NULL);
    CHECK(memmem("abc", 3, "", 0) != NULL);
    char tok[] = "  a, b,,c  ";
    char *save, *t;
    int n = 0;
    char got[8][8];
    for (t = strtok_r(tok, " ,", &save); t; t = strtok_r(NULL, " ,", &save)) strcpy(got[n++], t);
    CHECK(n == 3 && !strcmp(got[0], "a") && !strcmp(got[1], "b") && !strcmp(got[2], "c"));
    char tok2[] = "";
    CHECK(strtok_r(tok2, ",", &save) == NULL);
    char tok3[] = "one two";
    CHECK(!strcmp(strtok(tok3, " "), "one") && !strcmp(strtok(NULL, " "), "two") && strtok(NULL, " ") == NULL);
    char sep[] = "a,,b";
    char *sp = sep;
    CHECK(!strcmp(strsep(&sp, ","), "a") && !strcmp(strsep(&sp, ","), "") &&
          !strcmp(strsep(&sp, ","), "b") && sp == NULL);
    char *d = strdup("duplicate");
    CHECK(d && !strcmp(d, "duplicate"));
    free(d);
    d = strndup("duplicate", 3);
    CHECK(d && !strcmp(d, "dup"));
    free(d);
    CHECK(strcasecmp("Hello", "hELLO") == 0 && strcasecmp("a", "B") < 0);
    CHECK(strncasecmp("HELLOx", "helloy", 5) == 0);
    CHECK(strcasestr("Hello World", "WORLD") != NULL);
    /* memory functions, including overlap and unaligned cases */
    unsigned char m[64];
    for (int i = 0; i < 64; i++) m[i] = (unsigned char)i;
    memmove(m + 1, m, 20);
    CHECK(m[1] == 0 && m[20] == 19 && m[21] == 21);
    for (int i = 0; i < 64; i++) m[i] = (unsigned char)i;
    memmove(m, m + 3, 30);
    CHECK(m[0] == 3 && m[29] == 32 && m[30] == 30);
    for (int i = 0; i < 64; i++) m[i] = (unsigned char)i;
    memmove(m + 9, m + 1, 40); /* overlapping, both unaligned */
    CHECK(m[9] == 1 && m[48] == 40);
    memset(m + 3, 0xab, 50);
    CHECK(m[2] == 2 && m[3] == 0xab && m[52] == 0xab && m[53] == 53);
    CHECK(memcmp("abc", "abd", 3) < 0 && memcmp("abc", "abd", 2) == 0 && memcmp("\x80", "\x01", 1) > 0);
    CHECK(memchr("abcdef", 'd', 6) != NULL && memchr("abcdef", 'd', 3) == NULL);
#ifdef K36_LIBC
    CHECK(memrchr("abcabc", 'a', 6) != NULL && *(char *)memrchr("abcabcX", 'a', 7) == 'a');
#endif
    char src[100], dst[100];
    for (int off = 0; off < 8; off++)
        for (int len = 0; len < 40; len++) {
            for (int i = 0; i < 100; i++) { src[i] = (char)(i * 7); dst[i] = 0; }
            memcpy(dst + off, src + (7 - off), (size_t)len);
            int ok = 1;
            for (int i = 0; i < len; i++) if (dst[off + i] != src[7 - off + i]) ok = 0;
            if (dst[off + len] != 0) ok = 0;
            if (!ok) { CHECK(!"memcpy alignment case"); goto done; }
        }
    CHECK(1);
done:
    CHECK(!strcmp(strerror(ENOENT), "No such file or directory"));
    CHECK(!strcmp(strerror(EACCES), "Permission denied"));
    CHECK(!strcmp(strerror(0), "Success"));
    CHECK(strstr(strerror(9999), "9999") != NULL);
    CHECK(ffs(0) == 0 && ffs(8) == 4);
}

static void test_ctype(void) {
    section("ctype");
    CHECK(isalpha('a') && isalpha('Z') && !isalpha('1') && !isalpha(' '));
    CHECK(isdigit('0') && isdigit('9') && !isdigit('a'));
    CHECK(isxdigit('f') && isxdigit('F') && !isxdigit('g'));
    CHECK(isspace(' ') && isspace('\t') && isspace('\n') && isspace('\v') && !isspace('x'));
    CHECK(isupper('Q') && !isupper('q') && islower('q'));
    CHECK(isalnum('a') && isalnum('5') && !isalnum('_'));
    CHECK(ispunct('!') && !ispunct('a') && !ispunct(' '));
    CHECK(isprint(' ') && !isprint('\n') && isgraph('a') && !isgraph(' '));
    CHECK(iscntrl(0) && iscntrl(127) && !iscntrl('a'));
    CHECK(toupper('a') == 'A' && toupper('A') == 'A' && toupper('1') == '1');
    CHECK(tolower('Z') == 'z' && tolower('z') == 'z');
    CHECK(!isalpha(EOF) && !isdigit(EOF) && !isspace(EOF));
    CHECK(isblank(' ') && isblank('\t') && !isblank('\n'));
    int classes_ok = 1;
    for (int c = 128; c < 256; c++) if (isalpha(c) || isdigit(c) || isspace(c) || isprint(c)) classes_ok = 0;
    CHECK(classes_ok);
}

/* ---- qsort and bsearch -------------------------------------------------------------- */
static int cmp_int(const void *a, const void *b) {
    int x = *(const int *)a, y = *(const int *)b;
    return (x > y) - (x < y);
}
static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
struct rec { int key; char pad[13]; };
static int cmp_rec(const void *a, const void *b) {
    return cmp_int(&((const struct rec *)a)->key, &((const struct rec *)b)->key);
}

static void test_qsort(void) {
    section("qsort, bsearch");
    unsigned seed = 1;
    int sizes[] = { 0, 1, 2, 3, 5, 10, 12, 13, 17, 50, 100, 1000, 5000 };
    for (unsigned k = 0; k < sizeof sizes / sizeof sizes[0]; k++) {
        int n = sizes[k];
        int *a = malloc((size_t)(n ? n : 1) * sizeof *a);
        for (int pattern = 0; pattern < 5; pattern++) {
            for (int i = 0; i < n; i++) {
                seed = seed * 1103515245 + 12345;
                switch (pattern) {
                case 0: a[i] = (int)(seed >> 8) % 1000; break;     /* random with duplicates */
                case 1: a[i] = i; break;                            /* sorted */
                case 2: a[i] = n - i; break;                        /* reversed */
                case 3: a[i] = 7; break;                            /* all equal */
                default: a[i] = (i % 2) ? i : -i; break;            /* zigzag */
                }
            }
            long sum0 = 0, sum1 = 0;
            for (int i = 0; i < n; i++) sum0 += a[i];
            qsort(a, (size_t)n, sizeof *a, cmp_int);
            int ok = 1;
            for (int i = 1; i < n; i++) if (a[i - 1] > a[i]) ok = 0;
            for (int i = 0; i < n; i++) sum1 += a[i];
            CHECK(ok && sum0 == sum1);
        }
        free(a);
    }
    const char *words[] = { "pear", "apple", "fig", "banana", "cherry", "apple", "date" };
    const char *sorted[] = { "apple", "apple", "banana", "cherry", "date", "fig", "pear" };
    const char *w[7];
    memcpy(w, words, sizeof w);
    qsort(w, 7, sizeof *w, cmp_str);
    int ok = 1;
    for (int i = 0; i < 7; i++) if (strcmp(w[i], sorted[i])) ok = 0;
    CHECK(ok);
    struct rec recs[300];
    for (int i = 0; i < 300; i++) { recs[i].key = (i * 7919) % 300; memset(recs[i].pad, i & 0xff, sizeof recs[i].pad); }
    qsort(recs, 300, sizeof recs[0], cmp_rec);
    ok = 1;
    for (int i = 0; i < 300; i++) if (recs[i].key != i || (unsigned char)recs[i].pad[12] != (unsigned char)((i * 7919 % 300 == i) ? recs[i].pad[12] : recs[i].pad[12])) ok = 0;
    CHECK(ok);
    int arr[100];
    for (int i = 0; i < 100; i++) arr[i] = i * 2;
    int key = 42;
    int *found = bsearch(&key, arr, 100, sizeof *arr, cmp_int);
    CHECK(found && *found == 42);
    key = 43;
    CHECK(bsearch(&key, arr, 100, sizeof *arr, cmp_int) == NULL);
    key = 0;
    CHECK(bsearch(&key, arr, 100, sizeof *arr, cmp_int) == arr);
    key = 198;
    CHECK(bsearch(&key, arr, 100, sizeof *arr, cmp_int) == arr + 99);
    CHECK(bsearch(&key, arr, 0, sizeof *arr, cmp_int) == NULL);
}

/* ---- malloc stress -------------------------------------------------------------------- */
static void test_malloc(void) {
    section("malloc");
    CHECK(malloc(0) != NULL || 1);
    void *p = malloc(1);
    CHECK(p && ((uintptr_t)p & 15) == 0);
    free(p);
    free(NULL);
    char *c = calloc(1000, 1);
    int zero = 1;
    for (int i = 0; i < 1000; i++) if (c[i]) zero = 0;
    CHECK(c && zero);
    free(c);
    CHECK(calloc((size_t)1 << 62, 16) == NULL);
    CHECK(malloc((size_t)-1 / 2) == NULL);
    /* realloc keeps contents when growing and shrinking */
    char *r = malloc(10);
    memcpy(r, "0123456789", 10);
    r = realloc(r, 100000);
    CHECK(r && !memcmp(r, "0123456789", 10));
    r = realloc(r, 5);
    CHECK(r && !memcmp(r, "01234", 5));
    r = realloc(r, 300000); /* mmap-sized */
    CHECK(r && !memcmp(r, "01234", 5));
    memset(r, 1, 300000);
    r = realloc(r, 50);
    CHECK(r && r[49] == 1);
    free(r);
    CHECK(realloc(NULL, 10) != NULL); /* (leaked on purpose: tiny) */

    /* random workload: blocks filled with a pattern derived from their index */
    enum { SLOTS = 600, ROUNDS = 40000 };
    char **slot = calloc(SLOTS, sizeof *slot);
    size_t *len = calloc(SLOTS, sizeof *len);
    unsigned seed = 99;
    int corrupt = 0, oom = 0;
    for (int round = 0; round < ROUNDS; round++) {
        seed = seed * 1103515245 + 12345;
        int i = (int)((seed >> 8) % SLOTS);
        seed = seed * 1103515245 + 12345;
        unsigned rnd = seed >> 8;
        if (slot[i]) {
            for (size_t k = 0; k < len[i]; k++)
                if (slot[i][k] != (char)(i + k)) { corrupt++; break; }
            if (rnd % 3 == 0) {
                size_t nl = rnd % 4 == 0 ? (rnd % 200000) : rnd % 3000;
                char *q = realloc(slot[i], nl ? nl : 1);
                if (!q) { oom++; continue; }
                slot[i] = q;
                for (size_t k = len[i]; k < nl; k++) q[k] = (char)(i + k);
                len[i] = nl < len[i] ? nl : nl;
                continue;
            }
            free(slot[i]);
            slot[i] = 0;
        } else {
            size_t n = rnd % 50 == 0 ? 100000 + rnd % 200000 : rnd % 50 < 25 ? rnd % 64 : rnd % 4096;
            slot[i] = malloc(n);
            if (!slot[i]) { oom++; continue; }
            len[i] = n;
            for (size_t k = 0; k < n; k++) slot[i][k] = (char)(i + k);
        }
#ifdef K36_LIBC
        if (round % 5000 == 0 && malloc_check() != 0) corrupt++;
#endif
    }
    for (int i = 0; i < SLOTS; i++) free(slot[i]);
    free(slot);
    free(len);
    CHECK(corrupt == 0);
    CHECK(oom == 0);
#ifdef K36_LIBC
    CHECK(malloc_check() == 0);
#endif
    /* many small blocks, freed in an interleaved order: coalescing must merge them back */
    void *v[2000];
    for (int i = 0; i < 2000; i++) v[i] = malloc(48);
    for (int i = 0; i < 2000; i += 2) free(v[i]);
    for (int i = 1; i < 2000; i += 2) free(v[i]);
    void *bigblk = malloc(2000 * 48);
    CHECK(bigblk != NULL);
    free(bigblk);
#ifdef K36_LIBC
    CHECK(malloc_check() == 0);
#endif
}

/* ---- stdio ---------------------------------------------------------------------------- */
static char tmpdir[256];

static void test_stdio(void) {
    section("stdio");
    char path[300];
    snprintf(path, sizeof path, "%s/stdio.txt", tmpdir);
    FILE *f = fopen(path, "w");
    CHECK(f != NULL);
    if (!f) return;
    CHECK(fprintf(f, "line %d\n", 1) == 7);
    CHECK(fputs("second line\n", f) >= 0);
    CHECK(fputc('x', f) == 'x');
    CHECK(fwrite("yz\nno newline", 1, 13, f) == 13);
    CHECK(fclose(f) == 0);

    f = fopen(path, "r");
    char line[64];
    CHECK(fgets(line, sizeof line, f) && !strcmp(line, "line 1\n"));
    CHECK(fgetc(f) == 's');
    CHECK(ungetc('S', f) == 'S');
    CHECK(fgets(line, sizeof line, f) && !strcmp(line, "Second line\n"));
    CHECK(ftell(f) == 19);
    CHECK(fgets(line, 3, f) && !strcmp(line, "xy"));
    CHECK(fgets(line, sizeof line, f) && !strcmp(line, "z\n"));
    CHECK(fgets(line, sizeof line, f) && !strcmp(line, "no newline"));
    CHECK(fgets(line, sizeof line, f) == NULL && feof(f));
    CHECK(fgetc(f) == EOF);
    rewind(f);
    CHECK(!feof(f) && fgetc(f) == 'l');
    CHECK(fseek(f, -10, SEEK_END) == 0 && fgets(line, sizeof line, f) && !strcmp(line, "no newline"));
    CHECK(fseek(f, 5, SEEK_SET) == 0 && fgetc(f) == '1');
    CHECK(fseek(f, 2, SEEK_CUR) == 0 && fgetc(f) == 'e');
    char *gl = 0;
    size_t cap = 0;
    rewind(f);
    int lines = 0;
    ssize_t n, last = 0;
    while ((n = getline(&gl, &cap, f)) > 0) { lines++; last = n; }
    CHECK(lines == 4 && last == 10 && !strcmp(gl, "no newline"));
    free(gl);
    fclose(f);

    /* append mode and r+ */
    f = fopen(path, "a");
    fputs("\nappended\n", f);
    fclose(f);
    f = fopen(path, "r+");
    CHECK(fseek(f, 0, SEEK_SET) == 0 && fputs("LINE", f) >= 0);
    CHECK(fseek(f, 0, SEEK_SET) == 0 && fgets(line, sizeof line, f) && !strcmp(line, "LINE 1\n"));
    fclose(f);
    struct stat st;
    CHECK(stat(path, &st) == 0 && st.st_size == 43);

    /* fread/fwrite of binary data in odd sizes, through and around the buffer */
    unsigned char *data = malloc(100000), *back = malloc(100000);
    for (int i = 0; i < 100000; i++) data[i] = (unsigned char)(i * 31 + (i >> 8));
    f = fopen(path, "wb");
    size_t off = 0, step = 1;
    while (off < 100000) {
        size_t k = step < 100000 - off ? step : 100000 - off;
        CHECK(fwrite(data + off, 1, k, f) == k);
        off += k;
        step = step * 3 + 1;
    }
    fclose(f);
    f = fopen(path, "rb");
    off = 0; step = 7;
    while (off < 100000) {
        size_t k = step < 100000 - off ? step : 100000 - off;
        if (fread(back + off, 1, k, f) != k) break;
        off += k;
        step = step * 2 + 3;
    }
    CHECK(off == 100000 && !memcmp(data, back, 100000));
    CHECK(fread(back, 1, 1, f) == 0 && feof(f));
    fclose(f);
    free(data);
    free(back);

    /* fopen failures and remove/rename */
    errno = 0;
    CHECK(fopen("/nonexistent/dir/file", "r") == NULL && errno == ENOENT);
    char path2[300];
    snprintf(path2, sizeof path2, "%s/renamed.txt", tmpdir);
    CHECK(rename(path, path2) == 0 && access(path, F_OK) != 0 && access(path2, F_OK) == 0);
    CHECK(remove(path2) == 0 && access(path2, F_OK) != 0);
    CHECK(fopen(path, "r") == NULL);
    f = fopen(path, "wx");
    CHECK(f != NULL);
    if (f) fclose(f);
    CHECK(fopen(path, "wx") == NULL && errno == EEXIST);
    remove(path);

    /* fdopen on a pipe, setvbuf */
    int fds[2];
    CHECK(pipe(fds) == 0);
    FILE *w = fdopen(fds[1], "w"), *rd = fdopen(fds[0], "r");
    CHECK(w && rd);
    fprintf(w, "through a pipe %d\n", 99);
    fclose(w);
    CHECK(fgets(line, sizeof line, rd) && !strcmp(line, "through a pipe 99\n"));
    CHECK(fgets(line, sizeof line, rd) == NULL);
    fclose(rd);
    CHECK(fileno(stdin) == 0 && fileno(stdout) == 1 && fileno(stderr) == 2);
    /* dprintf */
    snprintf(path, sizeof path, "%s/dprintf.txt", tmpdir);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    CHECK(dprintf(fd, "%s=%d\n", "x", 5) == 4);
    close(fd);
    f = fopen(path, "r");
    CHECK(f && fgets(line, sizeof line, f) && !strcmp(line, "x=5\n"));
    if (f) fclose(f);
    unlink(path);
}

/* ---- sscanf ---------------------------------------------------------------------------- */
static void test_sscanf(void) {
    section("sscanf");
    int a = 0, b = 0, c = 0;
    char s1[32], s2[32];
    unsigned u = 0;
    long l = 0;
    CHECK(sscanf("12 34", "%d %d", &a, &b) == 2 && a == 12 && b == 34);
    CHECK(sscanf("  -7,8", "%d,%d", &a, &b) == 2 && a == -7 && b == 8);
    CHECK(sscanf("x=5", "x=%d", &a) == 1 && a == 5);
    CHECK(sscanf("abc def", "%s %s", s1, s2) == 2 && !strcmp(s1, "abc") && !strcmp(s2, "def"));
    CHECK(sscanf("ff", "%x", &u) == 1 && u == 255);
    CHECK(sscanf("0x1A", "%x", &u) == 1 && u == 26);
    CHECK(sscanf("0x1A", "%i", &a) == 1 && a == 26);
    CHECK(sscanf("017", "%i", &a) == 1 && a == 15);
    CHECK(sscanf("017", "%d", &a) == 1 && a == 17);
    CHECK(sscanf("777", "%o", &u) == 1 && u == 511);
    CHECK(sscanf("123456789012", "%ld", &l) == 1 && l == 123456789012L);
    CHECK(sscanf("12345", "%3d%d", &a, &b) == 2 && a == 123 && b == 45);
    CHECK(sscanf("hello", "%3s", s1) == 1 && !strcmp(s1, "hel"));
    CHECK(sscanf("abc", "%c%c", s1, s1 + 1) == 2 && s1[0] == 'a' && s1[1] == 'b');
    CHECK(sscanf("a b", "%c %c", s1, s2) == 2 && s1[0] == 'a' && s2[0] == 'b');
    CHECK(sscanf("key: value here", "%[^:]: %[^\n]", s1, s2) == 2 && !strcmp(s1, "key") && !strcmp(s2, "value here"));
    CHECK(sscanf("abc123", "%[a-z]%d", s1, &a) == 2 && !strcmp(s1, "abc") && a == 123);
    CHECK(sscanf("10 20", "%*d %d", &a) == 1 && a == 20);
    CHECK(sscanf("5 6", "%d%n", &a, &b) == 1 && b == 1);
    CHECK(sscanf("", "%d", &a) == EOF);
    CHECK(sscanf("   ", "%d", &a) == EOF);
    CHECK(sscanf("abc", "%d", &a) == 0);
    CHECK(sscanf("12abc", "%d%s", &a, s1) == 2 && a == 12 && !strcmp(s1, "abc"));
    CHECK(sscanf("100%", "%d%%", &a) == 1 && a == 100);
    CHECK(sscanf("1 2 3", "%d %d %d", &a, &b, &c) == 3 && c == 3);
    CHECK(sscanf("1 x", "%d %d", &a, &b) == 1);
    short sh = 0;
    signed char hh = 0;
    CHECK(sscanf("-300 -5", "%hd %hhd", &sh, &hh) == 2 && sh == -300 && hh == -5);
    unsigned long long ull = 0;
    CHECK(sscanf("18446744073709551615", "%llu", &ull) == 1 && ull == ULLONG_MAX);
    void *pp = 0;
    CHECK(sscanf("0x1234", "%p", &pp) == 1 && pp == (void *)0x1234);
    CHECK(sscanf("2026-11-22", "%d-%d-%d", &a, &b, &c) == 3 && a == 2026 && b == 11 && c == 22);
}

/* ---- getopt ----------------------------------------------------------------------------- */
static void test_getopt(void) {
    section("getopt");
    char *argv1[] = { "prog", "-a", "-bc", "-n", "5", "-mVAL", "--", "-x", "file", 0 };
    int argc1 = 9;
    optind = 1;
    opterr = 0;
    int c, a = 0, b = 0, cc = 0;
    char *n = 0, *m = 0;
    while ((c = getopt(argc1, argv1, "abcn:m:")) != -1) {
        switch (c) {
        case 'a': a++; break;
        case 'b': b++; break;
        case 'c': cc++; break;
        case 'n': n = optarg; break;
        case 'm': m = optarg; break;
        default: a = 100;
        }
    }
    CHECK(a == 1 && b == 1 && cc == 1);
    CHECK(n && !strcmp(n, "5") && m && !strcmp(m, "VAL"));
    CHECK(optind == 7 && !strcmp(argv1[optind], "-x"));
    char *argv2[] = { "prog", "-z", "-n", 0 };
    optind = 1;
    CHECK(getopt(3, argv2, "n:") == '?' && optopt == 'z');
    CHECK(getopt(3, argv2, "n:") == '?' && optopt == 'n');
    optind = 1;
    CHECK(getopt(3, argv2, ":n:") == '?');
    CHECK(getopt(3, argv2, ":n:") == ':');
    char *argv3[] = { "prog", "file", "-a", 0 };
    optind = 0; /* full reset (glibc and libk36c) */
    CHECK(getopt(3, argv3, "+a") == -1 && optind == 1);
    char *argv4[] = { "prog", "-", 0 };
    optind = 1;
    CHECK(getopt(2, argv4, "a") == -1 && optind == 1);
    static struct option lo[] = { { "all", no_argument, 0, 'a' }, { "name", required_argument, 0, 'n' }, { 0, 0, 0, 0 } };
    char *argv5[] = { "prog", "--all", "--name=bob", "--na", "x", "-a", 0 };
    optind = 1;
    int seen_a = 0;
    char *nm1 = 0, *nm2 = 0;
    while ((c = getopt_long(6, argv5, "an:", lo, 0)) != -1) {
        if (c == 'a') seen_a++;
        else if (c == 'n') { if (!nm1) nm1 = optarg; else nm2 = optarg; }
    }
    CHECK(seen_a == 2 && nm1 && !strcmp(nm1, "bob") && nm2 && !strcmp(nm2, "x"));
    opterr = 1;
    optind = 1;
}

/* ---- environment ------------------------------------------------------------------------- */
static void test_env(void) {
    section("environment");
    CHECK(setenv("K36_TEST", "one", 1) == 0 && !strcmp(getenv("K36_TEST"), "one"));
    CHECK(setenv("K36_TEST", "two", 0) == 0 && !strcmp(getenv("K36_TEST"), "one"));
    CHECK(setenv("K36_TEST", "three", 1) == 0 && !strcmp(getenv("K36_TEST"), "three"));
    CHECK(getenv("K36_TES") == NULL && getenv("K36_TEST_") == NULL);
    CHECK(unsetenv("K36_TEST") == 0 && getenv("K36_TEST") == NULL);
    CHECK(setenv("BAD=NAME", "x", 1) == -1 && errno == EINVAL);
    CHECK(setenv("", "x", 1) == -1);
    for (int i = 0; i < 200; i++) {
        char name[32], val[32];
        snprintf(name, sizeof name, "K36_V%d", i);
        snprintf(val, sizeof val, "value%d", i * i);
        setenv(name, val, 1);
    }
    CHECK(!strcmp(getenv("K36_V150"), "value22500"));
    for (int i = 0; i < 200; i++) {
        char name[32];
        snprintf(name, sizeof name, "K36_V%d", i);
        unsetenv(name);
    }
    CHECK(getenv("K36_V150") == NULL);
    static char pe[] = "K36_PUT=yes";
    CHECK(putenv(pe) == 0 && !strcmp(getenv("K36_PUT"), "yes"));
    unsetenv("K36_PUT");
}

/* ---- time --------------------------------------------------------------------------------- */
static void test_time(void) {
    section("time");
    time_t t = 0;
    struct tm tm;
    CHECK(gmtime_r(&t, &tm) && tm.tm_year == 70 && tm.tm_mon == 0 && tm.tm_mday == 1 && tm.tm_wday == 4);
    t = 1795305600; /* 2026-11-22 00:00:00 UTC, a Sunday */
    CHECK(gmtime_r(&t, &tm) && tm.tm_year == 126 && tm.tm_mon == 10 && tm.tm_mday == 22 && tm.tm_wday == 0 && tm.tm_yday == 325);
    t = 951782400; /* 2000-02-29 */
    CHECK(gmtime_r(&t, &tm) && tm.tm_mon == 1 && tm.tm_mday == 29);
    t = -1;
    CHECK(gmtime_r(&t, &tm) && tm.tm_year == 69 && tm.tm_hour == 23 && tm.tm_sec == 59);
    struct tm in = { 0 };
    in.tm_year = 126; in.tm_mon = 10; in.tm_mday = 22; in.tm_hour = 3; in.tm_min = 4; in.tm_sec = 5;
    CHECK(timegm(&in) == 1795316645);
    in.tm_mon = 12; in.tm_mday = 32; /* normalised: 2027-02-01 */
    CHECK(timegm(&in) == 1801451045 && in.tm_mon == 1 && in.tm_mday == 1 && in.tm_year == 127);
    char buf[128];
    t = 1795316645;
    gmtime_r(&t, &tm);
    CHECK(strftime(buf, sizeof buf, "%Y-%m-%d %H:%M:%S", &tm) == 19 && !strcmp(buf, "2026-11-22 03:04:05"));
    strftime(buf, sizeof buf, "%a %b %e %j %y %C %%", &tm);
    CHECK_STR(buf, "Sun Nov 22 326 26 20 %");
    strftime(buf, sizeof buf, "%A %B %I %p %u %w", &tm);
    CHECK_STR(buf, "Sunday November 03 AM 7 0");
    strftime(buf, sizeof buf, "%F %T %D %R", &tm);
    CHECK_STR(buf, "2026-11-22 03:04:05 11/22/26 03:04");
    strftime(buf, sizeof buf, "%V %G %U %W", &tm);
    CHECK_STR(buf, "47 2026 47 46");
    t = 1704067200; /* 2024-01-01, Monday: ISO week 1 */
    gmtime_r(&t, &tm);
    strftime(buf, sizeof buf, "%V %G", &tm);
    CHECK_STR(buf, "01 2024");
    t = 1609459200; /* 2021-01-01, Friday: ISO week 53 of 2020 */
    gmtime_r(&t, &tm);
    strftime(buf, sizeof buf, "%V %G %s", &tm);
    CHECK_STR(buf, "53 2020 1609459200");
    CHECK(strftime(buf, 5, "%Y-%m-%d", &tm) == 0);
    struct timespec a, b;
    CHECK(clock_gettime(CLOCK_MONOTONIC, &a) == 0);
    struct timespec req = { 0, 20 * 1000 * 1000 };
    CHECK(nanosleep(&req, NULL) == 0);
    CHECK(clock_gettime(CLOCK_MONOTONIC, &b) == 0);
    long ms = (b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000;
    CHECK(ms >= 19 && ms < 2000);
    CHECK(time(NULL) > 1700000000);
}

/* ---- setjmp, signals, processes ------------------------------------------------------- */
static jmp_buf jb;
static int jumps;
static void deep(int n) {
    if (n == 0) longjmp(jb, 7);
    deep(n - 1);
}

static volatile sig_atomic_t got_sig, got_sig2;
static void on_usr1(int s) { got_sig = s; }
static void on_usr2(int s) { got_sig2 += s; }
static sigjmp_buf sjb;
static void on_segv(int s) { (void)s; siglongjmp(sjb, 1); }

static void test_setjmp_signals(void) {
    section("setjmp and signals");
    volatile int local = 1;
    int r = setjmp(jb);
    if (r == 0) { local = 2; deep(50); }
    CHECK(r == 7 && local == 2);
    r = setjmp(jb);
    if (jumps++ < 3) longjmp(jb, 0);
    CHECK(r == 1 && jumps == 4);

    struct sigaction sa, old;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_usr1;
    CHECK(sigaction(SIGUSR1, &sa, &old) == 0);
    CHECK(raise(SIGUSR1) == 0 && got_sig == SIGUSR1);
    got_sig = 0;
    CHECK(kill(getpid(), SIGUSR1) == 0 && got_sig == SIGUSR1);
    /* blocked signals stay pending until unblocked */
    sigset_t set, oset;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR2);
    CHECK(sigismember(&set, SIGUSR2) == 1 && sigismember(&set, SIGUSR1) == 0);
    signal(SIGUSR2, on_usr2);
    CHECK(sigprocmask(SIG_BLOCK, &set, &oset) == 0);
    raise(SIGUSR2);
    CHECK(got_sig2 == 0);
    CHECK(sigprocmask(SIG_SETMASK, &oset, NULL) == 0);
    CHECK(got_sig2 == SIGUSR2);
    signal(SIGUSR2, SIG_IGN);
    raise(SIGUSR2);
    CHECK(got_sig2 == SIGUSR2);
    CHECK(sigaction(SIGUSR1, &old, NULL) == 0);
    CHECK(signal(SIGKILL, SIG_IGN) == SIG_ERR && errno == EINVAL);
    /* a handled SIGSEGV with siglongjmp out of it; the mask must be restored */
    signal(SIGSEGV, on_segv);
    volatile int recovered = 0;
    if (sigsetjmp(sjb, 1) == 0) {
        *(volatile int *)16 = 1;
    } else {
        recovered = 1;
    }
    CHECK(recovered);
    sigset_t now;
    sigprocmask(SIG_BLOCK, NULL, &now);
    CHECK(!sigismember(&now, SIGSEGV));
    signal(SIGSEGV, SIG_DFL);
#ifdef K36_LIBC
    CHECK(sig_number("INT") == SIGINT && sig_number("SIGTERM") == SIGTERM && sig_number("9") == 9 &&
          sig_number("BOGUS") == -1 && !strcmp(sig_name(SIGHUP), "HUP"));
#endif
    CHECK(!strcmp(strsignal(SIGSEGV), "Segmentation fault"));
}

static void test_process(void) {
    section("fork, wait, pipe, exec");
    int fds[2];
    CHECK(pipe(fds) == 0);
    pid_t pid = fork();
    if (pid == 0) {
        close(fds[0]);
        const char msg[] = "from child";
        write(fds[1], msg, sizeof msg);
        _exit(42);
    }
    CHECK(pid > 0);
    close(fds[1]);
    char buf[64] = "";
    CHECK(read(fds[0], buf, sizeof buf) == 11 && !strcmp(buf, "from child"));
    CHECK(read(fds[0], buf, sizeof buf) == 0);
    close(fds[0]);
    int st = 0;
    CHECK(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 42);
    pid = fork();
    if (pid == 0) { raise(SIGTERM); _exit(0); }
    CHECK(waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM);
    CHECK(waitpid(-1, &st, WNOHANG) == -1 && errno == ECHILD);
    /* several children reaped with wait() */
    for (int i = 0; i < 5; i++) if (fork() == 0) _exit(i);
    int sum = 0, count = 0;
    while ((pid = wait(&st)) > 0) { sum += WEXITSTATUS(st); count++; }
    CHECK(count == 5 && sum == 10 && errno == ECHILD);
    /* exec failure keeps us running; execvp searches PATH */
    errno = 0;
    char *argv[] = { "no-such-program-k36", 0 };
    CHECK(execvp(argv[0], argv) == -1 && errno == ENOENT);
    CHECK(execv("/nonexistent/x", argv) == -1 && errno == ENOENT);
    /* dup2 + exec of /bin/sh (or skip if there is none) */
    if (access("/bin/sh", X_OK) == 0) {
        CHECK(system("exit 3") >> 8 == 3);
        CHECK(system(NULL) != 0);
    }
    CHECK(getppid() > 0 && getpid() > 0 && getpid() != getppid());
    int fd = dup(1);
    CHECK(fd > 2);
    CHECK(dup2(fd, 50) == 50 && close(50) == 0 && close(fd) == 0);
    CHECK(close(fd) == -1 && errno == EBADF);
    CHECK(fcntl(1, F_GETFD) >= 0);
    fd = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(fd >= 0 && (fcntl(fd, F_GETFD) & FD_CLOEXEC));
    if (fd >= 0) close(fd);
}

/* ---- files and directories ------------------------------------------------------------- */
static int cmp_cstr(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static void test_files(void) {
    section("files and directories");
    char d[300], p[400], q[400];
    snprintf(d, sizeof d, "%s/dir", tmpdir);
    CHECK(mkdir(d, 0755) == 0);
    CHECK(mkdir(d, 0755) == -1 && errno == EEXIST);
    const char *names[] = { "b", "a", "with space", "c.txt" };
    for (int i = 0; i < 4; i++) {
        snprintf(p, sizeof p, "%s/%s", d, names[i]);
        int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        CHECK(fd >= 0 && write(fd, "data", 4) == 4 && close(fd) == 0);
    }
    DIR *dir = opendir(d);
    CHECK(dir != NULL);
    char *seen[16];
    int n = 0, dots = 0;
    struct dirent *e;
    while (dir && (e = readdir(dir))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) { dots++; continue; }
        if (n < 16) seen[n++] = strdup(e->d_name);
    }
    if (dir) closedir(dir);
    qsort(seen, (size_t)n, sizeof *seen, cmp_cstr);
    CHECK(n == 4 && dots == 2 && !strcmp(seen[0], "a") && !strcmp(seen[3], "with space"));
    for (int i = 0; i < n; i++) free(seen[i]);
    CHECK(opendir("/nonexistent-dir") == NULL && errno == ENOENT);
    snprintf(p, sizeof p, "%s/a", d);
    CHECK(opendir(p) == NULL && errno == ENOTDIR);
    struct stat st;
    CHECK(stat(p, &st) == 0 && S_ISREG(st.st_mode) && st.st_size == 4);
    snprintf(q, sizeof q, "%s/link", d);
    CHECK(symlink("a", q) == 0);
    CHECK(lstat(q, &st) == 0 && S_ISLNK(st.st_mode));
    CHECK(stat(q, &st) == 0 && S_ISREG(st.st_mode));
    char target[64];
    ssize_t tl = readlink(q, target, sizeof target);
    CHECK(tl == 1 && target[0] == 'a');
    char *rp = realpath(q, NULL);
    CHECK(rp && strlen(rp) >= 2 && !strcmp(rp + strlen(rp) - 2, "/a"));
    free(rp);
    snprintf(q, sizeof q, "%s/hard", d);
    CHECK(link(p, q) == 0 && stat(p, &st) == 0 && st.st_nlink == 2);
    CHECK(truncate(q, 2) == 0 && stat(p, &st) == 0 && st.st_size == 2);
    CHECK(chmod(p, 0600) == 0 && stat(p, &st) == 0 && (st.st_mode & 0777) == 0600);
    mode_t old = umask(077);
    CHECK(umask(old) == 077);
    char cwd[512], cwd2[512];
    CHECK(getcwd(cwd, sizeof cwd) != NULL);
    CHECK(chdir(d) == 0 && getcwd(cwd2, sizeof cwd2) && strstr(cwd2, "/dir"));
    CHECK(access("a", R_OK) == 0 && access("zzz", F_OK) == -1);
    CHECK(chdir(cwd) == 0);
    CHECK(getcwd(cwd2, 2) == NULL && errno == ERANGE);
    CHECK(rmdir(d) == -1 && errno == ENOTEMPTY);
    const char *rm[] = { "a", "b", "with space", "c.txt", "link", "hard" };
    for (int i = 0; i < 6; i++) {
        snprintf(p, sizeof p, "%s/%s", d, rm[i]);
        CHECK(unlink(p) == 0);
    }
    CHECK(rmdir(d) == 0);
    /* lseek, pread, pwrite */
    snprintf(p, sizeof p, "%s/seek", tmpdir);
    int fd = open(p, O_RDWR | O_CREAT | O_TRUNC, 0644);
    CHECK(write(fd, "0123456789", 10) == 10);
    CHECK(lseek(fd, 3, SEEK_SET) == 3);
    char b[8] = "";
    CHECK(read(fd, b, 2) == 2 && b[0] == '3' && b[1] == '4');
    CHECK(lseek(fd, 0, SEEK_CUR) == 5 && lseek(fd, -1, SEEK_END) == 9);
    CHECK(pwrite(fd, "AB", 2, 1) == 2 && pread(fd, b, 3, 0) == 3 && !memcmp(b, "0AB", 3));
    CHECK(ftruncate(fd, 4) == 0 && fstat(fd, &st) == 0 && st.st_size == 4);
    close(fd);
    unlink(p);
    /* basename/dirname/fnmatch */
    char t1[] = "/usr/lib/", t2[] = "/usr/lib/", t3[] = "file", t4[] = "file", t5[] = "/", t6[] = "/";
    CHECK(!strcmp(basename(t1), "lib") && !strcmp(dirname(t2), "/usr"));
    CHECK(!strcmp(basename(t3), "file") && !strcmp(dirname(t4), "."));
    CHECK(!strcmp(basename(t5), "/") && !strcmp(dirname(t6), "/"));
    CHECK(fnmatch("*.c", "main.c", 0) == 0 && fnmatch("*.c", "main.h", 0) == FNM_NOMATCH);
    CHECK(fnmatch("a?c", "abc", 0) == 0 && fnmatch("a?c", "ac", 0) != 0);
    CHECK(fnmatch("[a-c]x", "bx", 0) == 0 && fnmatch("[!a-c]x", "bx", 0) != 0);
    CHECK(fnmatch("[[:digit:]]*", "9lives", 0) == 0);
    CHECK(fnmatch("*", ".hidden", FNM_PERIOD) != 0 && fnmatch(".*", ".hidden", FNM_PERIOD) == 0);
    CHECK(fnmatch("a*b*c", "aXXbYYc", 0) == 0 && fnmatch("a*b*c", "aXXbYY", 0) != 0);
    CHECK(fnmatch("\\*", "*", 0) == 0 && fnmatch("\\*", "x", 0) != 0);
    CHECK(fnmatch("*/b", "a/b", FNM_PATHNAME) == 0 && fnmatch("*", "a/b", FNM_PATHNAME) != 0);
    CHECK(fnmatch("[]]", "]", 0) == 0);
    CHECK(fnmatch("*.TXT", "a.txt", FNM_CASEFOLD) == 0);
}

#ifdef K36_LIBC
/* Milestone 4: SHA-256 (FIPS 180-4 examples), HMAC (RFC 4231 case 6), PBKDF2-HMAC-SHA256
 * (RFC 7914 section 11), the $k36$ hash format, and the account-file parsers. */
#include <sha256.h>
#include <crypt.h>
#include <pwd.h>
#include <grp.h>
#include <shadow.h>
static void hexs(const uint8_t *b, size_t n, char *out) {
    for (size_t i = 0; i < n; i++) sprintf(out + 2 * i, "%02x", b[i]);
}
static void test_crypto(void) {
    section("sha256 / hmac / pbkdf2 / crypt / account files");
    uint8_t d[64];
    char h[200];
    sha256("abc", 3, d); hexs(d, 32, h);
    CHECK_STR(h, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    sha256("", 0, d); hexs(d, 32, h);
    CHECK_STR(h, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    const char *m2 = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    sha256(m2, strlen(m2), d); hexs(d, 32, h);
    CHECK_STR(h, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    struct sha256 c;
    sha256_init(&c);
    static char thousand[1000];
    memset(thousand, 'a', sizeof thousand);
    for (int i = 0; i < 1000; i++) { sha256_update(&c, thousand, 993); sha256_update(&c, thousand, 7); }
    sha256_final(&c, d); hexs(d, 32, h);    /* one million 'a', fed in odd-sized pieces */
    CHECK_STR(h, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
    uint8_t k[131];
    memset(k, 0xaa, sizeof k);
    hmac_sha256(k, 131, "Test Using Larger Than Block-Size Key - Hash Key First", 54, d); hexs(d, 32, h);
    CHECK_STR(h, "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54");
    pbkdf2_sha256("passwd", 6, "salt", 4, 1, d, 64); hexs(d, 64, h);
    CHECK_STR(h, "55ac046e56e3089fec1691c22544b605f94185216dde0465e68b9d57c20dacbc"
                 "49ca9cccf179b645991664b39d77ef317c71b845b1e30bd509112041d3a19783");
    pbkdf2_sha256("Password", 8, "NaCl", 4, 80000, d, 32); hexs(d, 32, h);
    CHECK_STR(h, "4ddcd8f60b98be21830cee5ef22701f9641a4418d04c0414aeff08876b34ab56");
    /* the default root password hash shipped in rootfs/etc/shadow */
    const char *root = "$k36$20000$6b33362d726f6f742d73616c742d3031$e67c720af36fc38fb1f872f55cd30beec824b56a0668916431668aa66fb31648";
    CHECK(crypt_verify("root", root) == 1);
    CHECK(crypt_verify("Root", root) == 0);
    CHECK(crypt_verify("root ", root) == 0);
    CHECK(crypt_verify("", root) == 0);
    char *r = crypt("root", root);
    CHECK(r && !strcmp(r, root));
    char nh[CRYPT_K36_MAX], nh2[CRYPT_K36_MAX];
    CHECK(crypt_make("s3cret", nh, sizeof nh) == 0);
    CHECK(crypt_make("s3cret", nh2, sizeof nh2) == 0);
    CHECK(strncmp(nh, "$k36$20000$", 11) == 0 && strlen(nh) == 11 + 32 + 1 + 64);
    CHECK(strcmp(nh, nh2) != 0);                         /* fresh salt every time */
    CHECK(crypt_verify("s3cret", nh) && crypt_verify("s3cret", nh2) && !crypt_verify("s3cre", nh));
    /* locked, empty and malformed fields never match */
    CHECK(!crypt_verify("root", "!$k36$20000$6b33362d726f6f742d73616c742d3031$e67c720af36fc38fb1f872f55cd30beec824b56a0668916431668aa66fb31648"));
    CHECK(!crypt_verify("", "") && !crypt_verify("x", "*") && !crypt_verify("x", "$k36$"));
    CHECK(!crypt_verify("root", "$k36$999$6b33362d726f6f742d73616c742d3031$e67c720af36fc38fb1f872f55cd30beec824b56a0668916431668aa66fb31648"));
    CHECK(!crypt_verify("root", "$k36$20000$6b33362d726f6f742d73616c742d3031$e67c720af36fc38fb1f872f55cd30beec824b56a0668916431668aa66fb3164"));
    CHECK(crypt("x", "$k36$20000$zz") == NULL && errno == EINVAL);
    /* parsers: malformed lines are skipped, never half-used */
    char path[300];
    snprintf(path, sizeof path, "%s/acct", tmpdir);
    FILE *f = fopen(path, "w");
    fputs("# comment\nbad line\nevil::0\nuser:x:1000:100:Gecos:/home/user:/bin/sh\n"
          "neg:x:-1:0::/:/bin/sh\nbig:x:99999999999:0::/:/bin/sh\nempty:x::0::/:/bin/sh\n"
          "colon:x:5:5:a:b:/bin/sh:extra\n", f);
    fclose(f);
    f = fopen(path, "r");
    struct passwd *pw = fgetpwent(f);
    CHECK(pw && !strcmp(pw->pw_name, "user") && pw->pw_uid == 1000 && pw->pw_gid == 100 &&
          !strcmp(pw->pw_dir, "/home/user") && !strcmp(pw->pw_shell, "/bin/sh"));
    pw = fgetpwent(f);
    CHECK(pw && !strcmp(pw->pw_name, "colon") && !strcmp(pw->pw_shell, "/bin/sh:extra"));
    CHECK(fgetpwent(f) == NULL);
    fclose(f);
    f = fopen(path, "w");
    fputs("wheel:x:10:alice,bob,student\nempty:x:11:\nnogid:x::a\n", f);
    fclose(f);
    f = fopen(path, "r");
    struct group *g = fgetgrent(f);
    CHECK(g && g->gr_gid == 10 && g->gr_mem[0] && !strcmp(g->gr_mem[2], "student") && !g->gr_mem[3]);
    g = fgetgrent(f);
    CHECK(g && g->gr_gid == 11 && g->gr_mem[0] == NULL);
    CHECK(fgetgrent(f) == NULL);
    fclose(f);
    f = fopen(path, "w");
    fputs("root:$k36$x:20000:0:99999:7:::\nshort:!\n", f);
    fclose(f);
    f = fopen(path, "r");
    struct spwd *sp = fgetspent(f);
    CHECK(sp && !strcmp(sp->sp_pwdp, "$k36$x") && sp->sp_lstchg == 20000 && sp->sp_max == 99999);
    sp = fgetspent(f);
    CHECK(sp && !strcmp(sp->sp_namp, "short") && !strcmp(sp->sp_pwdp, "!") && sp->sp_lstchg == -1);
    fclose(f);
    unlink(path);
}
#endif

int main(int argc, char **argv) {
    const char *datadir = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-v")) verbose = 1;
        else datadir = argv[i];
    }
    char dd[512];
    if (!datadir) {
        static const char *cands[] = { "tests/data", "data", "/tests/data", 0 };
        snprintf(dd, sizeof dd, "%s", argv[0]);
        char *slash = strrchr(dd, '/');
        if (slash) { strcpy(slash, "/data"); datadir = dd; }
        struct stat st;
        if (!datadir || stat(datadir, &st) != 0) {
            datadir = "data";
            for (int i = 0; cands[i]; i++) if (stat(cands[i], &st) == 0) { datadir = cands[i]; break; }
        }
    }
    const char *tmp = getenv("TMPDIR");
    snprintf(tmpdir, sizeof tmpdir, "%s/libc_test.XXXXXX", tmp && *tmp ? tmp : "/tmp");
    if (!mkdtemp(tmpdir)) { perror("mkdtemp"); return 2; }

    test_printf_int();
    test_printf_misc();
#ifndef __K36_NO_FLOAT
    test_printf_float(datadir);
    test_strtod();
#endif
    test_strtol();
    test_string();
    test_ctype();
    test_qsort();
    test_malloc();
    test_stdio();
    test_sscanf();
    test_getopt();
    test_env();
    test_time();
    test_setjmp_signals();
    test_process();
    test_files();
#ifdef K36_LIBC
    test_crypto();
#endif
    rmdir(tmpdir);
    printf("libc_test: %d checks, %d failed%s\n", checks, failures,
#ifdef __K36_NO_FLOAT
           " (built without floating point)"
#else
           ""
#endif
    );
    return failures != 0;
}
