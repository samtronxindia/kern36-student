#include <stdio.h>
#include <stddef.h>
int main(void) {
    printf("%zu %zu %zu %zu\n", sizeof(0x7fffffff), sizeof(0x80000000), sizeof(2147483647), sizeof(2147483648));
    printf("%zu %zu %zu\n", sizeof(0xffffffffffffffff), sizeof(1u), sizeof(1ull));
    printf("%d %d\n", 0x80000000 > 0, -2147483648 < 0);
    printf("%d %d %d %d\n", 0777, 0b1011, 0xAbC, 1000000);
    printf("%lu %llu\n", 0xffffffffffffffffUL, 01777777777777777777777ULL);
    printf("%d %d %d %d\n", 'a', '\n', '\0', '\x7f');
    printf("%d %d\n", '\377', (unsigned char)'\377');
    printf("%d\n", 'ab');
    printf("%d %d\n", L'x', u'y');
    int wide[] = L"hé";
    printf("%zu %d %d %d\n", sizeof wide / sizeof wide[0], wide[0], wide[1], wide[2]);
    unsigned short u16[] = u"ok";
    printf("%d %d\n", u16[0], u16[1]);
    printf("%s\n", u8"utf8 é");
    printf("%g %g %g %g\n", 1e3, 2.5e-2, .5, 5.);
    printf("%g %g\n", 0x1p4, 0x1.8p1);
    printf("%g\n", 1.5f + 0.25F);
    printf("[\a\b\f\v\r]\n" + 0 == 0 ? "x" : "y");
    printf("%s|\n", "tab\there");
    printf("%s\n", "oct\101\60x");
    printf("%s\n", "hex\x41\x42");
    printf("%zu\n", sizeof("a" "bc" "def"));
    const char *s = "multi"
                    "line"
                    "string";
    printf("%s\n", s);
    printf("%c%c%c\n", "abc"[0], *"xyz", *("pq" + 1));
    printf("%d\n", "\?\"\'\\"[1]);
    return 0;
}
