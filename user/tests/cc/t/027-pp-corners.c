#include <stdio.h>
#define EMPTY()
#define DEFER(x) x EMPTY()
#define PASTE(a, b) a ## b
#define PASTE3(a, b, c) a ## b ## c
#define STR(...) #__VA_ARGS__
#define XSTR(x) STR(x)
#define ID(x) x
#define APPLY(f, x) f(x)
#define TWICE(x) (2 * (x))
#define NARGS(...) NARGS_(__VA_ARGS__, 5, 4, 3, 2, 1, 0)
#define NARGS_(a, b, c, d, e, n, ...) n
#define HEADER <stdio.h>
#include HEADER
#define LONG_MACRO(a, \
                   b) \
    ((a) + \
     (b))
#define CHAR_TEST 'A'
#if CHAR_TEST == 65 && 'B' - 'A' == 1
#define CHAR_OK 1
#endif
#define FOO 1
#undef FOO
#ifdef FOO
#error FOO should be undefined
#endif
#define f(x) (x + 1)
#define g f
#define h(x) g(x) * 2
#if defined FOO || !defined(CHAR_OK)
#error bad
#elif 1 + 2 * 3 == 7 && (7 >> 1) == 3 && (-7 / 2) == -3 && (-7 % 2) == -1
#define ARITH_OK 1
#else
#error arithmetic
#endif
int PASTE(my, var) = 5;
int PASTE3(a, b, c) = 6;
int main(void) {
    printf("%d %d\n", myvar, abc);
    printf("%s\n", STR(a, b,   c));
    printf("%s\n", STR( spaces   inside  ));
    printf("%s\n", XSTR(TWICE(1 + 2)));
    printf("%s\n", STR("quoted \"inner\" \n"));
    printf("%d\n", APPLY(TWICE, 5));
    printf("%d %d %d\n", NARGS(a), NARGS(a, b, c), NARGS(1, 2, 3, 4, 5));
    printf("%d\n", LONG_MACRO(3, 4));
    printf("%d %d\n", CHAR_OK, ARITH_OK);
    printf("%d\n", h(10));
    printf("%d\n", ID(ID(ID(7))));
    printf("%d\n", TWICE(TWICE(TWICE(1))));
#define LOCAL 99
    printf("%d\n", LOCAL);
#undef LOCAL
#define LOCAL 100
    printf("%d\n", LOCAL);
    printf("%s %s\n", XSTR(__LINE__), STR(__LINE__));
    int line = __LINE__;
#line 1000 "renamed.c"
    printf("%d %s\n", __LINE__ - line > 0, __FILE__);
    return 0;
}
