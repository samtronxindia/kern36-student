#include <stdio.h>
#include <string.h>
#define SQ(x) ((x) * (x))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define STR(x) #x
#define XSTR(x) STR(x)
#define CAT(a, b) a##b
#define VA(fmt, ...) printf(fmt, __VA_ARGS__)
#define GNU_VA(fmt, args...) printf(fmt, args)
#define OPT(fmt, ...) printf(fmt __VA_OPT__(,) __VA_ARGS__)
#define COMMA(fmt, ...) printf(fmt, ##__VA_ARGS__)
#define NUM 42
#define EMPTY
#define F(x) x + 1
#define G F(2) * 2
#if defined(NUM) && NUM > 40
#define BIG 1
#elif NUM > 10
#define BIG 2
#else
#define BIG 3
#endif
#ifdef UNDEFINED_THING
#error "should not happen"
#endif
#ifndef __kcc__
#ifndef __GNUC__
#error "neither compiler"
#endif
#endif
#if 0
this is skipped ' unbalanced quote
#if 1
nested
#endif
#endif
#define LINE_STR XSTR(__LINE__)
int CAT(var, 1) = 7;
#undef NUM
#define NUM 43
int main(void) {
    printf("%d %d %d\n", SQ(3 + 1), MAX(4, 9), BIG);
    printf("%s %s\n", STR(a + b), XSTR(NUM));
    printf("%d\n", var1);
    VA("%d %d\n", 1, 2);
    GNU_VA("%s\n", "gnu");
    OPT("no args\n");
    OPT("%d args\n", 1);
    COMMA("comma none\n");
    COMMA("comma %d\n", 5);
    printf("%d\n", G);
    int self = 1;
#define self (self + 1)
    printf("%d\n", self EMPTY);
#undef self
    printf("%s\n", strrchr("/" __FILE__, '/') + 1);
    printf("%d %s\n", __LINE__, LINE_STR);
    printf("%d\n", __STDC__);
    printf("%ld\n", __STDC_VERSION__);
#if (1 ? 2 : 3) == 2 && !0 && (-1 < 0) && (0xffffffffffffffffu > 0)
    printf("expr ok\n");
#endif
#if (-1 > 0u)
    printf("unsigned compare ok\n");
#endif
    printf("%d\n", __COUNTER__ + __COUNTER__);
    return 0;
}
